/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * CISS Performant Transport Method
 * --------------------------------
 *
 * In the Simple Transport Method, every command completion must be collected
 * by reading the Outbound Post Queue register: one uncached PCI read per
 * completed command, plus a final read to discover that the queue is empty.
 * Under load this register traffic, performed with the controller mutex held,
 * limits the achievable I/O rate.
 *
 * The Performant Transport Method instead has the controller write completed
 * command tags into a reply queue in host memory.  Each 64-bit reply queue
 * entry contains the same tag value that would have been read from the Outbound
 * Post Queue, with the low bit used as a "cycle" indicator.  The driver starts
 * with an expected cycle value of 1; each time the controller wraps around the
 * queue it inverts the cycle bit it writes, so the driver can tell which
 * entries are new without any register access at all.  As the queue is sized
 * to hold one entry per command the controller may have outstanding, it can
 * never overflow.
 *
 * Commands are still submitted through the Inbound Post Queue register, but
 * the low four bits of the command address select an entry in a "block fetch"
 * table: the number of 16-byte units of the command block the controller must
 * read.  Our command blocks always have room for the maximum number of
 * scatter/gather entries; the fetch table lets the controller avoid reading
 * unused entries.  Command blocks are 32-byte aligned, so these low bits are
 * otherwise always zero.
 *
 * Performant mode also allows MSI-X interrupts to be used reliably; at least
 * some Smart Array firmware does not deliver MSI-X interrupts for Simple mode
 * completions.
 *
 * Because a controller reset may occur in panic context, where no allocation
 * is possible, the reply queue and the mapping of the Performant configuration
 * structure are allocated when Performant mode is first enabled during attach,
 * and retained (and re-armed) across controller resets.  They are freed by
 * smrt_perf_fini() during detach.
 *
 * The layout of the Performant configuration and the reply queue protocol are
 * described by the CISS specification; the FreeBSD ciss(4) driver was also
 * used as a reference for the behaviour of real controllers.
 */

#include <sys/scsi/adapters/smrt/smrt.h>

/*
 * Return the number of 16-byte units the controller must fetch for a command
 * block containing "nsg" scatter/gather entries.
 */
static uint32_t
smrt_perf_fetch_units(uint32_t nsg)
{
	size_t sz = offsetof(CommandList_t, SG) + nsg * sizeof (SGDescriptor_t);

	return ((uint32_t)((sz + 15) / 16));
}

/*
 * Select the block fetch table index for a command with "nsg" scatter/gather
 * entries.  The index must describe a fetch at least as large as the command.
 */
static uint_t
smrt_perf_fetch_index(uint32_t nsg)
{
	if (nsg == 0)
		return (CISS_PERF_FETCH_NONE);
	if (nsg == 1)
		return (CISS_PERF_FETCH_1);
	if (nsg == 2)
		return (CISS_PERF_FETCH_2);
	if (nsg <= 4)
		return (CISS_PERF_FETCH_4);
	if (nsg <= 8)
		return (CISS_PERF_FETCH_8);
	if (nsg <= 16)
		return (CISS_PERF_FETCH_16);
	if (nsg <= 32)
		return (CISS_PERF_FETCH_32);
	return (CISS_PERF_FETCH_MAX);
}

/*
 * The number of scatter/gather entries described by each block fetch table
 * index, other than CISS_PERF_FETCH_MAX which covers the whole command block.
 */
static const uint32_t smrt_perf_fetch_nsg[CISS_PERF_FETCH_COUNT] = {
	[CISS_PERF_FETCH_MAX] =		0,	/* computed at runtime */
	[CISS_PERF_FETCH_1] =		1,
	[CISS_PERF_FETCH_2] =		2,
	[CISS_PERF_FETCH_4] =		4,
	[CISS_PERF_FETCH_8] =		8,
	[CISS_PERF_FETCH_16] =		16,
	[CISS_PERF_FETCH_32] =		32,
	[CISS_PERF_FETCH_NONE] =	0,
};

static int
smrt_perf_map(smrt_t *smrt)
{
	uint32_t offset;

	if (smrt->smrt_perf_mapped) {
		return (DDI_SUCCESS);
	}

	if (ddi_in_panic()) {
		return (DDI_FAILURE);
	}

	offset = ddi_get32(smrt->smrt_ct_handle,
	    &smrt->smrt_ct->TransportMethodOffset);
	if (offset == 0 || offset == 0xffffffff) {
		dev_err(smrt->smrt_dip, CE_NOTE, "!performant transport "
		    "configuration offset invalid (%x)", offset);
		return (DDI_FAILURE);
	}

	if (ddi_regs_map_setup(smrt->smrt_dip, smrt->smrt_ct_bar,
	    (caddr_t *)&smrt->smrt_perf, smrt->smrt_ct_baseaddr + offset,
	    sizeof (CfgPerf_t), &smrt_dev_attributes,
	    &smrt->smrt_perf_handle) != DDI_SUCCESS) {
		dev_err(smrt->smrt_dip, CE_WARN, "could not map performant "
		    "transport configuration");
		return (DDI_FAILURE);
	}

	smrt->smrt_perf_mapped = B_TRUE;
	return (DDI_SUCCESS);
}

static int
smrt_perf_reply_alloc(smrt_t *smrt, uint32_t cnt)
{
	size_t sz = (size_t)cnt * sizeof (uint64_t);

	if (smrt->smrt_reply_va != NULL) {
		return (DDI_SUCCESS);
	}

	if (ddi_in_panic()) {
		return (DDI_FAILURE);
	}

	/*
	 * The reply queue must be physically contiguous and, as we program a
	 * zero upper address, below 4GB.  The command block DMA attributes
	 * provide both of these properties, but also limit a single segment to
	 * 64KB, which bounds the queue at 8192 entries.
	 */
	if (sz > 0x10000) {
		dev_err(smrt->smrt_dip, CE_NOTE, "!reply queue of %u entries "
		    "too large", cnt);
		return (DDI_FAILURE);
	}

	if (smrt_contig_alloc(smrt, &smrt->smrt_reply_dma, sz, KM_SLEEP,
	    (void **)&smrt->smrt_reply_va, &smrt->smrt_reply_pa) !=
	    DDI_SUCCESS) {
		dev_err(smrt->smrt_dip, CE_WARN, "could not allocate reply "
		    "queue");
		smrt->smrt_reply_va = NULL;
		return (DDI_FAILURE);
	}
	smrt->smrt_reply_cnt = cnt;

	return (DDI_SUCCESS);
}

/*
 * Reset the reply queue to its initial state: empty, with the controller
 * expected to write entries with a cycle bit of 1 on its first pass.
 */
static void
smrt_perf_reply_reset(smrt_t *smrt)
{
	bzero(smrt->smrt_reply_va,
	    (size_t)smrt->smrt_reply_cnt * sizeof (uint64_t));
	(void) ddi_dma_sync(smrt->smrt_reply_dma.smdma_dma_handle, 0, 0,
	    DDI_DMA_SYNC_FORDEV);
	smrt->smrt_reply_idx = 0;
	smrt->smrt_reply_cycle = 1;
}

/*
 * The CISS specification provides a separate field in the Configuration
 * Table (offset 0x54) for the maximum number of commands that may be
 * outstanding when using the Performant Transport Method.  If it is zero,
 * the limit is the same as for the Simple Transport Method (offset 0x20).
 */
static uint32_t
smrt_perf_get_cmdsoutmax(smrt_t *smrt)
{
	uint32_t n;

	if ((n = ddi_get32(smrt->smrt_ct_handle,
	    &smrt->smrt_ct->MaxPerfModeCmdsOutMax)) != 0) {
		return (n);
	}

	return (smrt_ctlr_get_cmdsoutmax(smrt));
}

int
smrt_ctlr_init_perf(smrt_t *smrt)
{
	uint32_t maxcmds, fetch_max, max_block_fetch, check_again;
	uint32_t support;
	ddi_acc_handle_t ph;
	CfgPerf_t *pc;

	VERIFY(smrt->smrt_ctlr_mode == SMRT_CTLR_MODE_UNKNOWN);

	support = ddi_get32(smrt->smrt_ct_handle,
	    &smrt->smrt_ct->TransportSupport);
	if ((support & CISS_CFGTBL_XPORT_PERFORMANT) == 0) {
		dev_err(smrt->smrt_dip, CE_NOTE, "!controller does not "
		    "support the performant transport method");
		return (DDI_FAILURE);
	}

	smrt->smrt_ctlr_mode = SMRT_CTLR_MODE_PERFORMANT;

	/*
	 * Disable device interrupts while we are setting up.
	 */
	smrt_intr_set(smrt, B_FALSE);

	if ((maxcmds = smrt_perf_get_cmdsoutmax(smrt)) == 0) {
		dev_err(smrt->smrt_dip, CE_WARN, "maximum outstanding "
		    "commands set to zero");
		goto fail;
	}

	/*
	 * Determine the number of Scatter/Gather List entries this controller
	 * supports, exactly as for the Simple Transport Method.
	 */
	if ((smrt->smrt_sg_cnt = smrt_ctlr_get_maxsgelements(smrt)) == 0) {
		smrt->smrt_sg_cnt = CISS_SGCNT_FALLBACK;
	} else if (smrt->smrt_sg_cnt > CISS_MAXSGENTRIES) {
		smrt->smrt_sg_cnt = CISS_MAXSGENTRIES;
	}

	/*
	 * The largest block fetch we need covers a command block with the
	 * maximum number of scatter/gather entries we will use.  If the
	 * controller cannot fetch that much in one go, we cannot safely use
	 * this transport method.
	 */
	fetch_max = smrt_perf_fetch_units(smrt->smrt_sg_cnt);
	max_block_fetch = ddi_get32(smrt->smrt_ct_handle,
	    &smrt->smrt_ct->MaxBlockFetchCount);
	if (max_block_fetch != 0 && fetch_max > max_block_fetch) {
		dev_err(smrt->smrt_dip, CE_NOTE, "!controller block fetch "
		    "limit (%u) too small for %u S/G entries", max_block_fetch,
		    smrt->smrt_sg_cnt);
		goto fail;
	}

	if (smrt_perf_map(smrt) != DDI_SUCCESS ||
	    smrt_perf_reply_alloc(smrt, maxcmds) != DDI_SUCCESS) {
		goto fail;
	}

	/*
	 * If this is a reinitialisation after a controller reset, the reply
	 * queue was sized on the first pass.  We must never allow more
	 * commands to be outstanding than there are reply queue entries.
	 */
	if (maxcmds > smrt->smrt_reply_cnt) {
		maxcmds = smrt->smrt_reply_cnt;
	}
	smrt->smrt_maxcmds = maxcmds;

	smrt_perf_reply_reset(smrt);

	/*
	 * Program the block fetch table and the reply queue.  We use a single
	 * reply queue.
	 */
	ph = smrt->smrt_perf_handle;
	pc = smrt->smrt_perf;
	for (uint_t i = 0; i < CISS_PERF_FETCH_COUNT; i++) {
		uint32_t units;

		if (i == CISS_PERF_FETCH_MAX) {
			units = fetch_max;
		} else {
			units = smrt_perf_fetch_units(
			    MIN(smrt_perf_fetch_nsg[i], smrt->smrt_sg_cnt));
		}
		ddi_put32(ph, &pc->FetchCount[i], units);
	}
	/*
	 * The CISS specification describes the reply queue as made up of
	 * 64-bit entries, one per outstanding command, but its table of
	 * Performant fields calls the size a count of "4-byte nodes".  The
	 * 4-byte form only applies when short tags (Requested Transport
	 * Method bit 29) are enabled, which we do not do.  Without short
	 * tags the controller writes the full 64-bit tag, and the size is
	 * the number of 64-bit entries, as other CISS drivers program it.
	 */
	ddi_put32(ph, &pc->ReplyQueueSize, smrt->smrt_reply_cnt);
	ddi_put32(ph, &pc->ReplyQueueCount, 1);
	ddi_put32(ph, &pc->ReplyQueueBankLo, 0);
	ddi_put32(ph, &pc->ReplyQueueBankHi, 0);
	for (uint_t i = 0; i < 4; i++) {
		ddi_put32(ph, &pc->ReplyQueue[i].AddrLo,
		    i == 0 ? smrt->smrt_reply_pa : 0);
		ddi_put32(ph, &pc->ReplyQueue[i].AddrHi, 0);
	}

	/*
	 * Zero the upper 32 bits of the address in the Controller.
	 */
	ddi_put32(smrt->smrt_ct_handle, &smrt->smrt_ct->Upper32Addr, 0);

	/*
	 * Set the Transport Method and flush the changes to the
	 * Configuration Table.
	 */
	smrt_cfgtbl_transport_set(smrt, CISS_CFGTBL_XPORT_PERFORMANT);
	if (smrt_cfgtbl_flush(smrt) != DDI_SUCCESS) {
		goto fail;
	}

	if (smrt_cfgtbl_transport_confirm(smrt,
	    CISS_CFGTBL_XPORT_PERFORMANT) != DDI_SUCCESS) {
		goto fail;
	}

	/*
	 * Check the outstanding command cap again now that the new Transport
	 * Method is active.  If the controller now allows fewer commands, we
	 * must honour that.  If it allows more, we stay with the number we
	 * sized the reply queue for.
	 */
	check_again = smrt_perf_get_cmdsoutmax(smrt);
	if (check_again != 0 && check_again < smrt->smrt_maxcmds) {
		dev_err(smrt->smrt_dip, CE_NOTE, "!maximum outstanding "
		    "commands reduced from %u to %u in performant mode",
		    smrt->smrt_maxcmds, check_again);
		smrt->smrt_maxcmds = check_again;
	}

	return (DDI_SUCCESS);

fail:
	smrt->smrt_ctlr_mode = SMRT_CTLR_MODE_UNKNOWN;
	return (DDI_FAILURE);
}

void
smrt_ctlr_teardown_perf(smrt_t *smrt)
{
	VERIFY(smrt->smrt_ctlr_mode == SMRT_CTLR_MODE_PERFORMANT);

	/*
	 * The reply queue and configuration mapping are retained so that they
	 * may be reused when the controller is reinitialised after a reset.
	 * They are released by smrt_perf_fini().
	 */
	smrt->smrt_ctlr_mode = SMRT_CTLR_MODE_UNKNOWN;
}

/*
 * Release the resources retained for the Performant Transport Method.  The
 * controller must no longer be using them: either it has been reset, or it was
 * never placed into Performant mode.
 */
void
smrt_perf_fini(smrt_t *smrt)
{
	VERIFY(smrt->smrt_ctlr_mode != SMRT_CTLR_MODE_PERFORMANT);

	if (smrt->smrt_reply_va != NULL && smrt->smrt_reply_leak) {
		dev_err(smrt->smrt_dip, CE_WARN, "leaking reply queue at %p as "
		    "the controller may still write to it",
		    (void *)smrt->smrt_reply_va);
		smrt->smrt_reply_va = NULL;
	}

	if (smrt->smrt_reply_va != NULL) {
		smrt_contig_free(&smrt->smrt_reply_dma);
		smrt->smrt_reply_va = NULL;
		smrt->smrt_reply_pa = 0;
		smrt->smrt_reply_cnt = 0;
	}

	if (smrt->smrt_perf_mapped) {
		ddi_regs_map_free(&smrt->smrt_perf_handle);
		smrt->smrt_perf = NULL;
		smrt->smrt_perf_mapped = B_FALSE;
	}
}

void
smrt_submit_perf(smrt_t *smrt, smrt_command_t *smcm)
{
	uint32_t nsg = smcm->smcm_va_cmd->Header.SGList;

	VERIFY0(smcm->smcm_pa_cmd & 0xf);
	smrt_put32(smrt, CISS_I2O_INBOUND_POST_Q, smcm->smcm_pa_cmd |
	    CISS_PERF_POST_BITS(smrt_perf_fetch_index(nsg)));
}

/*
 * Read the reply queue entry at the current consumer index.  Returns B_TRUE
 * if the entry has been written by the controller on the current pass.
 */
static boolean_t
smrt_perf_peek(smrt_t *smrt, uint32_t *raw)
{
	uint32_t idx = smrt->smrt_reply_idx;
	uint32_t ent;

	(void) ddi_dma_sync(smrt->smrt_reply_dma.smdma_dma_handle,
	    idx * sizeof (uint64_t), sizeof (uint64_t), DDI_DMA_SYNC_FORKERNEL);

	/*
	 * The tag occupies the low 32 bits of each 64-bit entry.
	 */
	ent = ddi_get32(smrt->smrt_reply_dma.smdma_acc_handle,
	    (uint32_t *)&smrt->smrt_reply_va[idx]);

	if (CISS_PERF_REPLY_CYCLE(ent) != smrt->smrt_reply_cycle) {
		return (B_FALSE);
	}

	*raw = ent;
	return (B_TRUE);
}

/*
 * Fetch a single completion from the reply queue, if one is available.
 * Returns B_TRUE and the raw tag value if a completion was retrieved.
 */
boolean_t
smrt_fetch_perf(smrt_t *smrt, uint32_t *raw)
{
	if (!smrt_perf_peek(smrt, raw)) {
		return (B_FALSE);
	}

	if (++smrt->smrt_reply_idx >= smrt->smrt_reply_cnt) {
		smrt->smrt_reply_idx = 0;
		smrt->smrt_reply_cycle ^= 1;
	}

	return (B_TRUE);
}

/*
 * Report whether there is at least one completion waiting in the reply queue,
 * without consuming it.
 */
boolean_t
smrt_reply_pending_perf(smrt_t *smrt)
{
	uint32_t raw;

	return (smrt_perf_peek(smrt, &raw));
}
