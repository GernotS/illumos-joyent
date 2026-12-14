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
 * Copyright 2016 Joyent, Inc.
 */

#include <sys/scsi/adapters/smrt/smrt.h>

/*
 * Fetch a single completion from the Outbound Post Queue, if one is available.
 * Returns B_TRUE and the raw queue value if a completion was retrieved.
 */
boolean_t
smrt_fetch_simple(smrt_t *smrt, uint32_t *raw)
{
	uint32_t opq = smrt_get32(smrt, CISS_I2O_OUTBOUND_POST_Q);

	if (opq == 0xffffffff) {
		return (B_FALSE);
	}

	*raw = opq;
	return (B_TRUE);
}

void
smrt_submit_simple(smrt_t *smrt, smrt_command_t *smcm)
{
	smrt_put32(smrt, CISS_I2O_INBOUND_POST_Q, smcm->smcm_pa_cmd);
}

int
smrt_ctlr_init_simple(smrt_t *smrt)
{
	VERIFY(smrt->smrt_ctlr_mode == SMRT_CTLR_MODE_UNKNOWN);

	if (smrt_cfgtbl_transport_has_support(smrt,
	    CISS_CFGTBL_XPORT_SIMPLE) != DDI_SUCCESS) {
		return (DDI_FAILURE);
	}
	smrt->smrt_ctlr_mode = SMRT_CTLR_MODE_SIMPLE;

	/*
	 * Disable device interrupts while we are setting up.
	 */
	smrt_intr_set(smrt, B_FALSE);

	if ((smrt->smrt_maxcmds = smrt_ctlr_get_cmdsoutmax(smrt)) == 0) {
		dev_err(smrt->smrt_dip, CE_WARN, "maximum outstanding "
		    "commands set to zero");
		return (DDI_FAILURE);
	}

	/*
	 * Determine the number of Scatter/Gather List entries this controller
	 * supports.  The maximum number we allow is CISS_MAXSGENTRIES: the
	 * number of elements in the static struct we use for command
	 * submission.
	 */
	if ((smrt->smrt_sg_cnt = smrt_ctlr_get_maxsgelements(smrt)) == 0) {
		/*
		 * The CISS specification states that if this value is
		 * zero, we should assume a value of 31 for compatibility
		 * with older firmware.
		 */
		smrt->smrt_sg_cnt = CISS_SGCNT_FALLBACK;

	} else if (smrt->smrt_sg_cnt > CISS_MAXSGENTRIES) {
		/*
		 * If the controller supports more than we have allocated,
		 * just cap the count at the allocation size.
		 */
		smrt->smrt_sg_cnt = CISS_MAXSGENTRIES;
	}

	/*
	 * Zero the upper 32 bits of the address in the Controller.
	 */
	ddi_put32(smrt->smrt_ct_handle, &smrt->smrt_ct->Upper32Addr, 0);

	/*
	 * Set the Transport Method and flush the changes to the
	 * Configuration Table.
	 */
	smrt_cfgtbl_transport_set(smrt, CISS_CFGTBL_XPORT_SIMPLE);
	if (smrt_cfgtbl_flush(smrt) != DDI_SUCCESS) {
		return (DDI_FAILURE);
	}

	if (smrt_cfgtbl_transport_confirm(smrt,
	    CISS_CFGTBL_XPORT_SIMPLE) != DDI_SUCCESS) {
		return (DDI_FAILURE);
	}

	/*
	 * Check the outstanding command cap a second time now that we have
	 * flushed out the new Transport Method.  This is entirely defensive;
	 * we do not expect this value to change.
	 */
	uint32_t check_again = smrt_ctlr_get_cmdsoutmax(smrt);
	if (check_again != smrt->smrt_maxcmds) {
		dev_err(smrt->smrt_dip, CE_WARN, "maximum outstanding commands "
		    "changed during initialisation (was %u, now %u)",
		    smrt->smrt_maxcmds, check_again);
		return (DDI_FAILURE);
	}

	return (DDI_SUCCESS);
}

void
smrt_ctlr_teardown_simple(smrt_t *smrt)
{
	VERIFY(smrt->smrt_ctlr_mode == SMRT_CTLR_MODE_SIMPLE);

	/*
	 * Due to the nominal simplicity of the simple mode, we have no
	 * particular teardown to perform as we do not allocate anything
	 * on the way up.
	 */
	smrt->smrt_ctlr_mode = SMRT_CTLR_MODE_UNKNOWN;
}
