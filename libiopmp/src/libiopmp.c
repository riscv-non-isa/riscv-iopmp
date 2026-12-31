/*
 * Copyright 2018-2026 Andes Technology Corporation. All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <string.h>

#include "libiopmp.h"
#include "libiopmp_def.h"

#include "iopmp_drv_common.h"
#include "iopmp_util.h"


#define IS_ALIGNED(x, a)    (((x) & ((a) - 1U)) == 0U)

#define MD_ENTRY_NUM_BITS   7
#define MAX_MD_ENTRY_NUM    ((1UL << MD_ENTRY_NUM_BITS) - 1U)

#define IOPMP_ADDR_SHIFT    2U

int libiopmp_major_version(void)
{
    return LIBIOPMP_VERSION_MAJOR;
}

int libiopmp_minor_version(void)
{
    return LIBIOPMP_VERSION_MINOR;
}

int libiopmp_extra_version(void)
{
    return LIBIOPMP_VERSION_EXTRA;
}

bool libiopmp_check_version(int major, int minor, int extra)
{
    if (major > libiopmp_major_version()) {
        return true;
    }

    if (major == libiopmp_major_version() && minor > libiopmp_minor_version()) {
        return true;
    }

    if (major == libiopmp_major_version() &&
        minor == libiopmp_minor_version() && extra > libiopmp_extra_version()) {
        return true;
    }

    return false;
}

/**
 * \brief Check if the model of IOPMP is Rapid-K, Dynamic-K, or Compact-K
 *
 * \param[in] iopmp             The IOPMP instance to be checked
 *
 * \retval 1 if model is xxx-K
 * \retval 0 if model is not xxx-K
 */
static bool is_k_model(IOPMP_t *iopmp)
{
    return iopmp->mdcfg_fmt == IOPMP_MDCFG_FMT_1 ||
           iopmp->mdcfg_fmt == IOPMP_MDCFG_FMT_2;
}

static void cache_mdcfg_table(IOPMP_t *iopmp);

static enum iopmp_error init_instance(IOPMP_t *iopmp, uintptr_t addr,
                                      uint8_t srcmd_fmt, uint8_t mdcfg_fmt,
                                      uint32_t impid)
{
    const struct iopmp_driver *drv;

    if (srcmd_fmt > IOPMP_SRCMD_FMT_2 || mdcfg_fmt > IOPMP_MDCFG_FMT_2) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* A vendor driver claims an implementation ID of its own */
    for (int i = 0; iopmp_drivers[i] != NULL; i++) {
        drv = iopmp_drivers[i];
        if (srcmd_fmt == drv->srcmd_fmt && mdcfg_fmt == drv->mdcfg_fmt &&
            impid == drv->impid) {
            (void)memset(iopmp, 0, sizeof(*iopmp));
            iopmp_assert(drv->init != NULL);
            return drv->init(iopmp, addr);
        }
    }

    if (impid != IOPMP_IMPID_NOT_SPECIFIED) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* Every model the specification defines initializes the same way */
    (void)memset(iopmp, 0, sizeof(*iopmp));

    return iopmp_drv_init_common(iopmp, addr, srcmd_fmt, mdcfg_fmt, NULL);
}

enum iopmp_error iopmp_init(IOPMP_t *iopmp, uintptr_t addr, uint8_t srcmd_fmt,
                            uint8_t mdcfg_fmt, uint32_t impid)
{
    enum iopmp_error ret;

    ret = init_instance(iopmp, addr, srcmd_fmt, mdcfg_fmt, impid);
    if (ret == IOPMP_OK) {
        cache_mdcfg_table(iopmp);
    }

    return ret;
}

enum iopmp_error iopmp_get_vendor_id(IOPMP_t *iopmp, uint32_t *vendor)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (vendor == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *vendor = iopmp->vendor;
    return IOPMP_OK;
}

enum iopmp_error iopmp_get_specver(IOPMP_t *iopmp, uint32_t *specver)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (specver == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *specver = iopmp->specver;
    return IOPMP_OK;
}

enum iopmp_error iopmp_get_impid(IOPMP_t *iopmp, uint32_t *impid)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (impid == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *impid = iopmp->impid;
    return IOPMP_OK;
}

enum iopmp_error iopmp_lock_prio_entry_num(IOPMP_t *iopmp)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->non_prio_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (iopmp->prio_ent_prog == 0U) {
        return IOPMP_OK;
    }

    /* If HWCFG2.prio_ent_prog is not wired to 0, this operation is mandatory */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_prio_entry_num != NULL)) {
        iopmp->ops_override->lock_prio_entry_num(iopmp);
    } else {
        generic_lock_prio_entry_num(iopmp);
    }
    iopmp->prio_ent_prog = false; /* update local cache */

    return IOPMP_OK;
}

enum iopmp_error iopmp_lock_rrid_transl(IOPMP_t *iopmp)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->rrid_transl_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (iopmp->rrid_transl_prog == 0U) {
        return IOPMP_OK;
    }

    /*
     * If HWCFG3.rrid_transl_prog is not wired to 0, this operation is mandatory
     */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_rrid_transl != NULL)) {
        iopmp->ops_override->lock_rrid_transl(iopmp);
    } else {
        generic_lock_rrid_transl(iopmp);
    }
    iopmp->rrid_transl_prog = false;    /* update local cache */

    return IOPMP_OK;
}

void iopmp_set_enable(IOPMP_t *iopmp)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    /* Already enabled. */
    if (iopmp->enable == 1U) {
        return;
    }

    /* HWCFG0.enable is mandatory W1SS bit */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->enable != NULL)) {
        iopmp->ops_override->enable(iopmp);
    } else {
        generic_enable(iopmp);
    }
    iopmp->enable = true;   /* update local cache */
}

enum iopmp_error iopmp_set_prio_entry_num(IOPMP_t *iopmp, uint16_t *num_entry)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->non_prio_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (iopmp->prio_ent_prog == 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    if (num_entry == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /*
     * If HWCFG2.prio_ent_prog is not wired to 0, this operation is mandatory
     */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_prio_entry_num != NULL)) {
        ret = iopmp->ops_override->set_prio_entry_num(iopmp, num_entry);
    } else {
        ret = generic_set_prio_entry_num(iopmp, num_entry);
    }
    /* HWCFG2.prio_entry is WARL field. We always update local cache for it */
    iopmp->prio_entry_num = *num_entry;

    return ret;
}

enum iopmp_error iopmp_get_rrid_transl_prog(IOPMP_t *iopmp,
                                            bool *rrid_transl_prog)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->rrid_transl_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid_transl_prog == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *rrid_transl_prog = (iopmp->rrid_transl_prog == 1U);
    return IOPMP_OK;
}

enum iopmp_error iopmp_get_rrid_transl(IOPMP_t *iopmp, uint16_t *rrid_transl)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->rrid_transl_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid_transl == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *rrid_transl = iopmp->rrid_transl;
    return IOPMP_OK;
}

enum iopmp_error iopmp_set_rrid_transl(IOPMP_t *iopmp, uint16_t *rrid_transl)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->rrid_transl_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (iopmp->rrid_transl_prog == 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    if (rrid_transl == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /*
     * If HWCFG3.rrid_transl_prog is not wired to 0, this operation is mandatory
     */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_rrid_transl != NULL)) {
        ret = iopmp->ops_override->set_rrid_transl(iopmp, rrid_transl);
    } else {
        ret = generic_set_rrid_transl(iopmp, rrid_transl);
    }
    /* HWCFG3.rrid_transl is WARL field. We always update local cache for it */
    iopmp->rrid_transl = *rrid_transl;

    return ret;
}

enum iopmp_error iopmp_stall_transactions_by_mds(IOPMP_t *iopmp, uint64_t *mds,
                                                 bool exempt, bool polling)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->stall_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /*
     * According to the specification:
     * MDSTALL can be written at most once and before a resume. Writing a
     * non-zero value to MDSTALL multiple times after a resume leads to RRIDs'
     * stall states being undefined.
     * Thus, we forbid the operation if IOPMP is stalling some transactions.
     */
    if (iopmp->is_stalling == 1U) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /*
     * Catch an unselectable MD here rather than through the read-back below.
     * Writing MDSTALL stalls transactions, so letting the write go ahead would
     * disturb traffic only to undo it again.
     */
    if ((*mds & ~iopmp->stall_md_mask) != 0U) {
        *mds &= iopmp->stall_md_mask;
        return IOPMP_ERR_ILLEGAL_VALUE;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->stall_by_mds != NULL)) {
        ret = iopmp->ops_override->stall_by_mds(iopmp, mds, exempt, polling);
    } else {
        ret = generic_stall_by_mds(iopmp, mds, exempt, polling);
    }
    if (ret == IOPMP_OK) {
        iopmp->is_stalling = true;
    }

    return ret;
}

enum iopmp_error iopmp_resume_transactions(IOPMP_t *iopmp, bool polling)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->stall_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* We forbid the operation if IOPMP was not stalling any transactions */
    if (iopmp->is_stalling == 0U) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->resume_transactions != NULL)) {
        ret = iopmp->ops_override->resume_transactions(iopmp, polling);
    } else {
        ret = generic_resume_transactions(iopmp, polling);
    }
    if (ret == IOPMP_OK) {
        iopmp->is_stalling = false;
    }

    return ret;
}

static enum iopmp_error poll_mdstall_common(IOPMP_t *iopmp,
                                            bool polling,
                                            bool stall_or_resume,
                                            bool *done)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->stall_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* Poll a stall only during one, and a resume only outside of one */
    if ((iopmp->is_stalling == 1U) != stall_or_resume) {
        return IOPMP_ERR_NOT_EXIST;
    }

    if (done == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->poll_mdstall != NULL)) {
        *done = iopmp->ops_override->poll_mdstall(iopmp, polling,
                                                  stall_or_resume);
    } else {
        *done = generic_poll_mdstall(iopmp, polling, stall_or_resume);
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_transactions_are_stalled(IOPMP_t *iopmp, bool polling,
                                                bool *stalled)
{
    return poll_mdstall_common(iopmp, polling, true, stalled);
}

enum iopmp_error iopmp_transactions_are_resumed(IOPMP_t *iopmp, bool polling,
                                                bool *resumed)
{
    return poll_mdstall_common(iopmp, polling, false, resumed);
}

enum iopmp_error iopmp_probe_stall_by_md(IOPMP_t *iopmp, uint64_t *mds)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->stall_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* The probe stalls and then resumes, which MDSTALL forbids in the middle
     * of a stall that is already in progress */
    if (iopmp->is_stalling == 1U) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    *mds = GENMASK_64((iopmp->md_num - 1U), 0U);
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->stall_by_mds != NULL)) {
        ret = iopmp->ops_override->stall_by_mds(iopmp, mds, false, false);
    } else {
        ret = generic_stall_by_mds(iopmp, mds, false, false);
    }
    if (ret == IOPMP_OK) {
        /* Every MD was accepted, so undo the stall the probe just caused */
        if ((iopmp->ops_override != NULL) &&
            (iopmp->ops_override->resume_transactions != NULL)) {
            ret = iopmp->ops_override->resume_transactions(iopmp, true);
        } else {
            ret = generic_resume_transactions(iopmp, true);
        }
        iopmp->is_stalling = (ret != IOPMP_OK) ? 1U : 0U;
    } else if ((ret == IOPMP_ERR_ILLEGAL_VALUE) &&
               (iopmp->is_stalling == 0U)) {
        /* A narrower read-back is the answer, not a failure, and
         * stall_by_mds() has already resumed on our behalf */
        ret = IOPMP_OK;
    } else {
        /* Any other error is reported as it is */
    }

    if (ret == IOPMP_OK) {
        iopmp->stall_md_mask = *mds;
    }

    return ret;
}

/**
 * \brief Write RRIDSCP with given op and return the stat
 *
 * \param[in] iopmp             The IOPMP instance to be set
 * \param[in,out] rrid          Input the RRID to be stalled. Output WARL value
 * \param[in] op                The desired operation of RRIDSCP
 * \param[out] stat             The pointer to store the RRIDSCP.stat
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_INVALID_PARAMETER if given \p rrid or \p stat is NULL
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if given \p rrid is out of bounds
 * \retval IOPMP_ERR_NOT_SUPPORTED if \p iopmp does not support stall by RRID
 * \retval IOPMP_ERR_ILLEGAL_VALUE if the written \p rrid does not match the
 *         actual value. The actual value is output via \p rrid
 * \retval IOPMP_ERR_NOT_ALLOWED if \p op is not a query and \p iopmp is not
 *         stalling transactions
 */
static enum iopmp_error set_rridscp_common(IOPMP_t *iopmp, uint32_t *rrid,
                                           enum iopmp_rridscp_op op,
                                           uint32_t *stat)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->support_stall_by_rrid == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if ((rrid == NULL) || (stat == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (*rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* RRIDSCP selects RRIDs only between the MDSTALL write and the resume */
    if ((op != IOPMP_RRIDSCP_OP_QUERY) && (iopmp->is_stalling == 0U)) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_rridscp != NULL)) {
        return iopmp->ops_override->set_rridscp(iopmp, rrid, op, stat);
    } else {
        return generic_set_rridscp(iopmp, rrid, op, stat);
    }
}

enum iopmp_error iopmp_stall_cherry_pick_rrid(IOPMP_t *iopmp, uint32_t *rrid,
                                              bool select,
                                              uint32_t *stat)
{
    enum iopmp_rridscp_op op;

    op = select ? IOPMP_RRIDSCP_OP_STALL : IOPMP_RRIDSCP_OP_DONT_STALL;
    return set_rridscp_common(iopmp, rrid, op, stat);
}

enum iopmp_error iopmp_query_stall_stat_by_rrid(IOPMP_t *iopmp, uint32_t *rrid,
                                                uint32_t *stat)
{
    return set_rridscp_common(iopmp, rrid, IOPMP_RRIDSCP_OP_QUERY, stat);
}

enum iopmp_error iopmp_get_locked_md(IOPMP_t *iopmp, uint64_t *mds,
                                     bool *mdlck_lock)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if ((mds == NULL) || (mdlck_lock == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *mds = iopmp->mdlck_md;
    *mdlck_lock = (iopmp->mdlck_lock == 1U);

    return IOPMP_OK;
}

enum iopmp_error iopmp_lock_md(IOPMP_t *iopmp, uint64_t *mds, bool mdlck_lock)
{
    enum iopmp_error ret;
    uint64_t valid_mdlck_md_mask;
    uint64_t mds_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    mds_req = *mds;

    /* Early return for both zero input */
    if ((mds_req == 0U) && !mdlck_lock) {
        return IOPMP_OK;
    }

    /* Check if given 'mds' contains unsupported MD bits */
    valid_mdlck_md_mask = ((uint64_t)1 << iopmp->md_num) - 1U;
    if (mds_req > valid_mdlck_md_mask) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* Already locked */
    if (iopmp->mdlck_lock == 1U) {
        if ((mds_req & iopmp->mdlck_md) == mds_req &&
            mdlck_lock == iopmp->mdlck_lock) {
            return IOPMP_OK;
        } else {
            return IOPMP_ERR_REG_IS_LOCKED;
        }
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_md_lock != NULL)) {
        ret = iopmp->ops_override->set_md_lock(iopmp, mds, mdlck_lock);
    } else {
        ret = srcmd_fmt_0_2_set_md_lock(iopmp, mds, mdlck_lock);
    }
    /*
     * MDLCK.md and MDLCKH.mdh are WARL fields. We always update local data
     * cache for them.
     */
    iopmp->mdlck_lock = mdlck_lock ? 1U : 0U;
    iopmp->mdlck_md = *mds;

    return ret;
}

enum iopmp_error iopmp_lock_mdcfg(IOPMP_t *iopmp, uint32_t *md_num, bool lock)
{
    enum iopmp_error ret;
    uint32_t mdcfglck_f;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (md_num == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    mdcfglck_f = *md_num;

    if (iopmp->mdcfglck_f == mdcfglck_f && iopmp->mdcfglck_lock == lock) {
        return IOPMP_OK;                /* MDCFGLCK is already what we want */
    }

    /* f >= md_num locks every MDCFG, so take any f that MDCFGLCK.f holds */
    if (mdcfglck_f > IOPMP_MD_NUM_MAX) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (iopmp->mdcfglck_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED; /* Already locked */
    }

    if (iopmp->mdcfglck_f > mdcfglck_f) {
        return IOPMP_ERR_NOT_ALLOWED;   /* Should be monotonically increased */
    }

    /* MDCFGLCK is mandatory register in MDCFG_FMT=0 */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_mdcfg != NULL)) {
        ret = iopmp->ops_override->lock_mdcfg(iopmp, md_num, lock);
    } else {
        ret = mdcfg_fmt_0_lock_mdcfg(iopmp, md_num, lock);
    }
    /* Update local data cache */
    iopmp->mdcfglck_lock = lock ? 1U : 0U;
    iopmp->mdcfglck_f = (uint8_t)*md_num;

    return ret;
}

enum iopmp_error iopmp_is_mdcfglck_locked(IOPMP_t *iopmp, bool *locked)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (locked == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *locked = (iopmp->mdcfglck_lock == 1U);
    return IOPMP_OK;
}

enum iopmp_error iopmp_get_locked_mdcfg_num(IOPMP_t *iopmp, uint32_t *md_num)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (md_num == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *md_num = iopmp->mdcfglck_f;
    return IOPMP_OK;
}

enum iopmp_error iopmp_lock_entries(IOPMP_t *iopmp, uint32_t *entry_num,
                                    bool lock)
{
    enum iopmp_error ret;
    uint32_t entry_num_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (entry_num == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    entry_num_req = *entry_num;

    if (iopmp->entrylck_f == entry_num_req && iopmp->entrylck_lock == lock) {
        return IOPMP_OK;                /* ENTRYLCK is already what we want */
    }

    /* f >= entry_num locks every entry, so take any f that ENTRYLCK.f holds */
    if (entry_num_req > IOPMP_ENTRY_NUM_MAX) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (iopmp->entrylck_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED; /* Already locked */
    }

    if (iopmp->entrylck_f > entry_num_req) {
        return IOPMP_ERR_NOT_ALLOWED;   /* Should be monotonically increased */
    }

    /* ENTRYLCK is mandatory register */

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_entries != NULL)) {
        ret = iopmp->ops_override->lock_entries(iopmp, entry_num, lock);
    } else {
        ret = generic_lock_entries(iopmp, entry_num, lock);
    }
    iopmp->entrylck_lock = lock ? 1U : 0U;
    iopmp->entrylck_f = (uint16_t)*entry_num;

    return ret;
}

void iopmp_lock_err_cfg(IOPMP_t *iopmp)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return;
    }

    /* ERR_CFG.l is mandatory W1SS bit */

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_err_cfg != NULL)) {
        iopmp->ops_override->lock_err_cfg(iopmp);
    } else {
        generic_lock_err_cfg(iopmp);
    }
    iopmp->err_cfg_lock = true; /* update local cache */
}

enum iopmp_error iopmp_set_global_intr(IOPMP_t *iopmp, bool enable)
{
    enum iopmp_error ret = IOPMP_OK;
    bool enable_hw = enable;

    iopmp_assert(iopmp_is_initialized(iopmp));

    /* Already enabled or disabled? */
    if (iopmp->intr_enable == enable) {
        return IOPMP_OK;
    }

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* ERR_CFG.ie is WARL */

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_global_intr != NULL)) {
        ret = iopmp->ops_override->set_global_intr(iopmp, &enable_hw);
    } else {
        ret = generic_set_global_intr(iopmp, &enable_hw);
    }
    iopmp->intr_enable = enable_hw ? 1U : 0U;   /* update local cache */

    return ret;
}

enum iopmp_error iopmp_set_global_err_resp(IOPMP_t *iopmp, bool *suppress)
{
    enum iopmp_error ret;
    bool suppress_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (suppress == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    suppress_req = *suppress;

    /* Already suppressed or expressed? */
    if (iopmp->err_resp_suppress == suppress_req) {
        return IOPMP_OK;
    }

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* ERR_CFG.rs is optional */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_global_err_resp != NULL)) {
        ret = iopmp->ops_override->set_global_err_resp(iopmp, suppress);
    } else {
        ret = generic_set_global_err_resp(iopmp, suppress);
    }
    iopmp->err_resp_suppress = *suppress ? 1U : 0U;   /* update local cache */

    return ret;
}

enum iopmp_error iopmp_set_msi_sel(IOPMP_t *iopmp, bool *enable)
{
    enum iopmp_error ret;
    bool enable_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->msi_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (enable == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    enable_req = *enable;

    /* Already enabled or disabled? */
    if (iopmp->msi_sel == enable_req) {
        return IOPMP_OK;
    }

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* ERR_CFG.msi_sel can be programmable or hardwired */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_msi_sel != NULL)) {
        ret = iopmp->ops_override->set_msi_sel(iopmp, enable);
    } else {
        ret = generic_set_msi_sel(iopmp, enable);
    }
    iopmp->msi_sel = *enable ? 1U : 0U;   /* update local cache */

    return ret;
}

enum iopmp_error iopmp_get_msi_addr(IOPMP_t *iopmp, uint64_t *msiaddr64)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->msi_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (msiaddr64 == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *msiaddr64 = iopmp->msiaddr64;

    return IOPMP_OK;
}

enum iopmp_error iopmp_get_msi_data(IOPMP_t *iopmp, uint16_t *msidata)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->msi_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (msidata == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *msidata = iopmp->msidata;

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_msi_info(IOPMP_t *iopmp, uint64_t *msiaddr64,
                                    uint16_t *msidata)
{
    enum iopmp_error ret;
    uint64_t msiaddr64_req;
    uint16_t msidata_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->msi_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if ((msiaddr64 == NULL) || (msidata == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    msiaddr64_req = *msiaddr64;
    msidata_req = *msidata;

    /* Already set? */
    if (iopmp->msiaddr64 == msiaddr64_req && iopmp->msidata == msidata_req) {
        return IOPMP_OK;
    }

    /*
     * If HWCFG0.addrh_en=0, IOPMP only implements ERR_MSIADDR which contains
     * bits 33 to 2 of the address.
     */
    if ((iopmp->addrh_en == 0U) && msiaddr64_req > 0x3FFFFFFFFU) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* ERR_CFG.msidata only supports maximum to 11 bits */
    if (msidata_req > 0x7FFU) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_msi_info != NULL)) {
        ret = iopmp->ops_override->set_msi_info(iopmp, msiaddr64, msidata);
    } else {
        ret = generic_set_msi_info(iopmp, msiaddr64, msidata);
    }
    /*
     * ERR_CFG.msidata, ERR_MSIADDR and ERR_MSIADDRH are WARL registers.
     * We need to always update local data cache for them.
     */
    iopmp->msiaddr64 = *msiaddr64;
    iopmp->msidata = *msidata;

    return ret;
}

enum iopmp_error iopmp_get_and_clear_msi_werr(IOPMP_t *iopmp, bool *msi_werr)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->msi_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (msi_werr == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* If HWCFG2.msi_en=1, this operation is mandatory */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_and_clear_msi_werr != NULL)) {
        iopmp->ops_override->get_and_clear_msi_werr(iopmp, msi_werr);
    } else {
        generic_get_and_clear_msi_werr(iopmp, msi_werr);
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_stall_violation_en(IOPMP_t *iopmp, bool *enable)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->stall_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (enable == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (iopmp->stall_violation_en == *enable) {   /* Already set */
        return IOPMP_OK;
    }

    /* Already locked? */
    if (iopmp->err_cfg_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* Updating stall_violation_en during Steps 1 to 3 is undefined */
    if (iopmp->is_stalling == 1U) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    /* Even if HWCFG2.stall_en=1, ERR_CFG.stall_violation_en can be hardwired */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_stall_violation_en != NULL)) {
        ret = iopmp->ops_override->set_stall_violation_en(iopmp, enable);
    } else {
        ret = generic_set_stall_violation_en(iopmp, enable);
    }
    iopmp->stall_violation_en = *enable ? 1U : 0U;

    return ret;
}

enum iopmp_error iopmp_check_pending_interrupt(IOPMP_t *iopmp, bool *pending)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (pending == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /*
     * ERR_INFO.v is also the interrupt pending bit, so it is implemented even
     * if the error capture record is not implemented.
     */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->check_pending_interrupt != NULL)) {
        iopmp->ops_override->check_pending_interrupt(iopmp, pending);
    } else {
        generic_check_pending_interrupt(iopmp, pending);
    }

    return IOPMP_OK;
}

void iopmp_invalidate_error(IOPMP_t *iopmp)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    /*
     * ERR_INFO.v is also the interrupt pending bit, so it is implemented and
     * must be cleared even if the error capture record is not implemented.
     */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->invalidate_error != NULL)) {
        iopmp->ops_override->invalidate_error(iopmp);
    } else {
        generic_invalidate_error(iopmp);
    }
}

enum iopmp_error iopmp_capture_error(IOPMP_t *iopmp,
                                     IOPMP_ERR_REPORT_t *err_report,
                                     bool invalidate)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->no_err_rec == 1U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (err_report == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->capture_error != NULL)) {
        return iopmp->ops_override->capture_error(iopmp, err_report,
                                                  invalidate);
    } else {
        return generic_capture_error(iopmp, err_report, invalidate);
    }
}

enum iopmp_error iopmp_mfr_get_sv_window(IOPMP_t *iopmp, uint16_t *svi,
                                         uint16_t *svw)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->mfr_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if ((svi == NULL) || (svw == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* If HWCFG2.mfr_en=1, this operation is mandatory */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_sv_window != NULL)) {
        return iopmp->ops_override->get_sv_window(iopmp, svi, svw);
    } else {
        return generic_get_sv_window(iopmp, svi, svw);
    }
}

enum iopmp_error iopmp_lock_srcmd_table_fmt_0(IOPMP_t *iopmp, uint32_t rrid)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_srcmd_table != NULL)) {
        return iopmp->ops_override->lock_srcmd_table(iopmp, rrid, 0);
    } else {
        return srcmd_fmt_0_lock_srcmd_table(iopmp, rrid, 0);
    }
}

enum iopmp_error iopmp_is_srcmd_table_fmt_0_locked(IOPMP_t *iopmp,
                                                   uint32_t rrid,
                                                   bool *locked)
{
    uint64_t mds;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (locked == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* Get current SRCMD_EN(rrid) */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_association_rrid_md != NULL)) {
        iopmp->ops_override->get_association_rrid_md(iopmp, rrid, &mds, locked);
    } else {
        srcmd_fmt_0_get_association_rrid_md(iopmp, rrid, &mds, locked);
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_lock_srcmd_table_fmt_2(IOPMP_t *iopmp, uint32_t mdidx)
{
    enum iopmp_error ret;
    uint64_t mds;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_2) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    mds = (uint64_t)1 << mdidx;
    if ((iopmp->mdlck_md & mds) == mds) {
        return IOPMP_OK;
    }

    if (iopmp->mdlck_lock == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->lock_srcmd_table != NULL)) {
        ret = iopmp->ops_override->lock_srcmd_table(iopmp, 0, mdidx);
    } else {
        ret = srcmd_fmt_2_lock_srcmd_table(iopmp, 0, mdidx);
    }
    if (ret == IOPMP_OK) {
        iopmp->mdlck_md |= mds;
    }

    return ret;
}

enum iopmp_error iopmp_is_srcmd_table_fmt_2_locked(IOPMP_t *iopmp,
                                                   uint32_t mdidx,
                                                   bool *locked)
{
    uint64_t mds, checked_md;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_2) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (locked == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    mds = iopmp->mdlck_md;
    checked_md = (uint64_t)1 << mdidx;
    *locked = (checked_md & mds) == checked_md;

    return IOPMP_OK;
}

enum iopmp_error iopmp_get_rrid_md_association(IOPMP_t *iopmp, uint32_t rrid,
                                               uint64_t *mds, bool *lock)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if ((lock == NULL) || (mds == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (iopmp->srcmd_fmt == IOPMP_SRCMD_FMT_0) {
        /* Check SRCMD table */
        if ((iopmp->ops_override != NULL) &&
            (iopmp->ops_override->get_association_rrid_md != NULL)) {
            iopmp->ops_override->get_association_rrid_md(iopmp, rrid, mds,
                                                         lock);
        } else {
            srcmd_fmt_0_get_association_rrid_md(iopmp, rrid, mds, lock);
        }
    } else if (iopmp->srcmd_fmt == IOPMP_SRCMD_FMT_1) {
        /* RRID i is hardwired to MD i only for i < HWCFG0.md_num */
        if (rrid < iopmp->md_num) {
            *mds = (uint64_t)1 << rrid;
        } else {
            *mds = 0;
        }
        *lock = true;
    } else if (iopmp->srcmd_fmt == IOPMP_SRCMD_FMT_2) {
        /* Every RRID implicitly associates all implemented memory domains */
        *mds = GENMASK_64((iopmp->md_num - 1U), 0U);
        *lock = true;
    } else {
        /* iopmp_init() rejects any other format, so this cannot be reached */
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_rrid_md_association(IOPMP_t *iopmp, uint32_t rrid,
                                               uint64_t mds_set,
                                               uint64_t mds_clr,
                                               uint64_t *mds,
                                               bool lock)
{
    uint64_t valid_mds;
    bool is_srcmd_en_locked;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_0) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    valid_mds = GENMASK_64((iopmp->md_num - 1U), 0U);
    if (mds_set > valid_mds || mds_clr > valid_mds) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* One of selected MDs has been locked by MDLCK */
    if ((iopmp->mdlck_md & (mds_set | mds_clr)) != 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* Get current SRCMD_EN(rrid) */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_association_rrid_md != NULL)) {
        iopmp->ops_override->get_association_rrid_md(iopmp, rrid, mds,
                                                     &is_srcmd_en_locked);
    } else {
        srcmd_fmt_0_get_association_rrid_md(iopmp, rrid, mds,
                                            &is_srcmd_en_locked);
    }

    if (is_srcmd_en_locked) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* Set new MD bitmap */
    *mds |= mds_set;
    /* Clear new MD bitmap */
    *mds &= ~mds_clr;

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_association_rrid_md != NULL)) {
        return iopmp->ops_override->set_association_rrid_md(iopmp, rrid, mds,
                                                            lock);
    } else {
        return srcmd_fmt_0_set_association_rrid_md(iopmp, rrid, mds, lock);
    }
}

enum iopmp_error iopmp_set_md_permission(IOPMP_t *iopmp, uint32_t rrid,
                                         uint32_t mdidx, bool *r, bool *w)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_2) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (rrid >= iopmp->rrid_num || mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if ((r == NULL) || (w == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if ((iopmp->mdlck_md & ((uint64_t)1 << mdidx)) != 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* This operation is mandatory for SRCMD_FMT_2 */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_md_permission != NULL)) {
        return iopmp->ops_override->set_md_permission(iopmp, rrid, mdidx, r, w);
    } else {
        return srcmd_fmt_2_set_md_permission(iopmp, rrid, mdidx, r, w);
    }
}

/**
 * \brief Write a MD's SRCMD_PERM(H) without checking the MD first
 *
 * \param[in] iopmp             The IOPMP instance to be written
 * \param[in] mdidx             The MD whose permissions are written
 * \param[in,out] cfg           The desired permissions. On
 *                              IOPMP_ERR_ILLEGAL_VALUE its srcmd_perm_val
 *                              holds the actual value
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_ILLEGAL_VALUE if the written value does not match the
 *         actual value
 *
 * \note The caller has to have checked SRCMD_FMT, \p mdidx and MDLCK
 *       already. A driver replacing set_md_permission_multi reaches the write
 *       from here
 */
static enum iopmp_error set_md_permission_multi_nocheck(
    IOPMP_t *iopmp, uint32_t mdidx, IOPMP_SRCMD_PERM_CFG_t *cfg)
{
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_md_permission_multi != NULL)) {
        return iopmp->ops_override->set_md_permission_multi(iopmp, mdidx, cfg);
    } else {
        return srcmd_fmt_2_set_md_permission_multi(iopmp, mdidx, cfg);
    }
}

/* Whether SRCMD_PERM(H) value @perm gives permissions only to existing RRIDs */
static bool check_srcmd_perm_rrid(IOPMP_t *iopmp, uint64_t perm)
{
    uint64_t implemented = UINT64_MAX;

    if (iopmp->rrid_num < IOPMP_MAX_RRID_SRCMD_FMT_2) {
        implemented = ((uint64_t)1 << (2U * (uint32_t)iopmp->rrid_num)) - 1U;
    }

    return (perm & ~implemented) == 0U;
}

enum iopmp_error iopmp_set_md_permission_multi(IOPMP_t *iopmp, uint32_t mdidx,
                                               IOPMP_SRCMD_PERM_CFG_t *cfg)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_2) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (cfg == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (!check_srcmd_perm_rrid(iopmp,
                               cfg->srcmd_perm_mask & cfg->srcmd_perm_val)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if ((iopmp->mdlck_md & ((uint64_t)1 << mdidx)) != 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    return set_md_permission_multi_nocheck(iopmp, mdidx, cfg);
}

void iopmp_set_srcmd_perm_cfg_nocheck(IOPMP_SRCMD_PERM_CFG_t *cfg,
                                      uint32_t rrid, bool r, bool w)
{
    uint64_t shift, mask, val;

    shift = (uint64_t)rrid << 1;
    mask  = (uint64_t)IOPMP_SRCMD_PERM_MASK << shift;
    val   = (((uint64_t)w << 1) | ((uint64_t)r << 0)) << shift;
    cfg->srcmd_perm_mask |= mask;
    cfg->srcmd_perm_val   = (cfg->srcmd_perm_val & ~mask) | (val & mask);
}

enum iopmp_error iopmp_set_srcmd_perm_cfg(IOPMP_SRCMD_PERM_CFG_t *cfg,
                                          uint32_t rrid, bool r, bool w)
{
    if (cfg == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (rrid >= IOPMP_MAX_RRID_SRCMD_FMT_2) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    iopmp_set_srcmd_perm_cfg_nocheck(cfg, rrid, r, w);
    return IOPMP_OK;
}

/**
 * \brief (SPS only) Validate what every SPS setter shares, reading
 * SRCMD_EN(rrid) once
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] rrid              The RRID to be set
 * \param[in] mds_set           The desired MDs to set permission to \p rrid
 * \param[in] mds_clr           The desired MDs to clear permission to \p rrid
 *
 * \retval IOPMP_OK if the request may be applied
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if given \p rrid or the MD bitmaps are out
 *         of bounds
 * \retval IOPMP_ERR_REG_IS_LOCKED if a selected MD has been locked by MDLCK,
 *         or SRCMD_EN(rrid) has been locked by SRCMD_EN.l
 */
static enum iopmp_error sps_check(IOPMP_t *iopmp, uint32_t rrid,
                                  uint64_t mds_set, uint64_t mds_clr)
{
    uint64_t valid_mds, srcmd_mds;
    bool is_srcmd_en_locked;

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    valid_mds = GENMASK_64((iopmp->md_num - 1U), 0U);
    if (mds_set > valid_mds || mds_clr > valid_mds) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* One of selected MDs has been locked by MDLCK */
    if ((iopmp->mdlck_md & (mds_set | mds_clr)) != 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* Get current SRCMD_EN(rrid) */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_association_rrid_md != NULL)) {
        iopmp->ops_override->get_association_rrid_md(iopmp, rrid, &srcmd_mds,
                                                     &is_srcmd_en_locked);
    } else {
        srcmd_fmt_0_get_association_rrid_md(iopmp, rrid, &srcmd_mds,
                                            &is_srcmd_en_locked);
    }

    return is_srcmd_en_locked ? IOPMP_ERR_REG_IS_LOCKED : IOPMP_OK;
}

/** The SRCMD_{R|W|X} register an SPS helper is to work on */
enum iopmp_sps_perm {
    IOPMP_SPS_PERM_R,
    IOPMP_SPS_PERM_W,
    IOPMP_SPS_PERM_X,
};

/**
 * \brief (SPS only) Read SRCMD_{R|W|X}(rrid).md
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] rrid              The RRID to be got
 * \param[in] perm              The permission to be got
 *
 * \return SRCMD_{R|W|X}(rrid).md
 */
static uint64_t sps_read(IOPMP_t *iopmp, uint32_t rrid,
                         enum iopmp_sps_perm perm)
{
    switch (perm) {
    case IOPMP_SPS_PERM_R:
        return ext_sps_get_srcmd_r_64_md(iopmp, rrid);
    case IOPMP_SPS_PERM_W:
        return ext_sps_get_srcmd_w_64_md(iopmp, rrid);
    default:
        return ext_sps_get_srcmd_x_64_md(iopmp, rrid);
    }
}

/**
 * \brief (SPS only) Write one of SRCMD_{R|W|X}(rrid), assuming sps_check()
 * has already accepted \p rrid, \p mds_set and \p mds_clr
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] rrid              The RRID to be set
 * \param[in] mds_set           The desired MDs to set permission to \p rrid
 * \param[in] mds_clr           The desired MDs to clear permission to \p rrid
 * \param[out] mds              The pointer to an integer to store WARL value of
 *                              SRCMD_{R|W|X}.md after setting
 * \param[in] perm              The permission to be set
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_ILLEGAL_VALUE if the written \p mds does not match the
 *         actual values
 */
static enum iopmp_error sps_apply(IOPMP_t *iopmp, uint32_t rrid,
                                  uint64_t mds_set, uint64_t mds_clr,
                                  uint64_t *mds, enum iopmp_sps_perm perm)
{
    *mds = sps_read(iopmp, rrid, perm);

    /* Set new MD bitmap */
    *mds |= mds_set;
    /* Clear new MD bitmap */
    *mds &= ~mds_clr;

    switch (perm) {
    case IOPMP_SPS_PERM_R:
        return ext_sps_set_srcmd_r_64_md(iopmp, rrid, mds);
    case IOPMP_SPS_PERM_W:
        return ext_sps_set_srcmd_w_64_md(iopmp, rrid, mds);
    default:
        return ext_sps_set_srcmd_x_64_md(iopmp, rrid, mds);
    }
}

/**
 * \brief (SPS only) Set RRID's read/write/instruction fetch permission to MDs
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] rrid              The RRID to be set
 * \param[in] mds_set           The desired MDs to set permission to \p rrid
 * \param[in] mds_clr           The desired MDs to clear permission to \p rrid
 * \param[out] mds              The pointer to an integer to store WARL value of
 *                              SRCMD_{R|W|X}.md after setting
 * \param[in] perm              The permission to be set
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if given \p rrid or \p mds is out of bounds
 * \retval IOPMP_ERR_INVALID_PARAMETER if given \p mds is NULL
 * \retval IOPMP_ERR_REG_IS_LOCKED if register has been locked by SRCMD_EN.l, or
 *         a selected MD has been locked by MDLCK
 * \retval IOPMP_ERR_ILLEGAL_VALUE if the written \p mds does not match the
 *         actual values
 */
static enum iopmp_error sps_set(IOPMP_t *iopmp, uint32_t rrid,
                                uint64_t mds_set, uint64_t mds_clr,
                                uint64_t *mds, enum iopmp_sps_perm perm)
{
    enum iopmp_error ret;

    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    ret = sps_check(iopmp, rrid, mds_set, mds_clr);
    if (ret != IOPMP_OK) {
        return ret;
    }

    return sps_apply(iopmp, rrid, mds_set, mds_clr, mds, perm);
}

/**
 * \brief (SPS only) Get RRID's read/write/instruction fetch permission to MDs
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] rrid              The RRID to be checked
 * \param[out] mds              Pointer to variable to output permission
 * \param[in] perm              The permission to be got
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if given \p rrid is out of bounds
 * \retval IOPMP_ERR_INVALID_PARAMETER if given \p mds is NULL
 */
static enum iopmp_error sps_get(IOPMP_t *iopmp, uint32_t rrid, uint64_t *mds,
                                enum iopmp_sps_perm perm)
{
    if (rrid >= iopmp->rrid_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *mds = sps_read(iopmp, rrid, perm);

    return IOPMP_OK;
}

enum iopmp_error iopmp_sps_set_rrid_md_read(IOPMP_t *iopmp, uint32_t rrid,
                                            uint64_t mds_set,
                                            uint64_t mds_clr,
                                            uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_set(iopmp, rrid, mds_set, mds_clr, mds, IOPMP_SPS_PERM_R);
}

enum iopmp_error iopmp_sps_get_rrid_md_read(IOPMP_t *iopmp, uint32_t rrid,
                                            uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_get(iopmp, rrid, mds, IOPMP_SPS_PERM_R);
}

enum iopmp_error iopmp_sps_set_rrid_md_write(IOPMP_t *iopmp, uint32_t rrid,
                                             uint64_t mds_set,
                                             uint64_t mds_clr,
                                             uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_set(iopmp, rrid, mds_set, mds_clr, mds, IOPMP_SPS_PERM_W);
}

enum iopmp_error iopmp_sps_get_rrid_md_write(IOPMP_t *iopmp, uint32_t rrid,
                                             uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_get(iopmp, rrid, mds, IOPMP_SPS_PERM_W);
}

enum iopmp_error iopmp_sps_set_rrid_md_insn_fetch(IOPMP_t *iopmp, uint32_t rrid,
                                                  uint64_t mds_set,
                                                  uint64_t mds_clr,
                                                  uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_set(iopmp, rrid, mds_set, mds_clr, mds, IOPMP_SPS_PERM_X);
}

enum iopmp_error iopmp_sps_get_rrid_md_insn_fetch(IOPMP_t *iopmp, uint32_t rrid,
                                                  uint64_t *mds)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    return sps_get(iopmp, rrid, mds, IOPMP_SPS_PERM_X);
}

enum iopmp_error iopmp_sps_set_rrid_md_rwx(IOPMP_t *iopmp, uint32_t rrid,
                                           uint64_t mds_set_r,
                                           uint64_t mds_clr_r,
                                           uint64_t mds_set_w,
                                           uint64_t mds_clr_w,
                                           uint64_t mds_set_x,
                                           uint64_t mds_clr_x,
                                           uint64_t *mds_r,
                                           uint64_t *mds_w,
                                           uint64_t *mds_x)
{
    enum iopmp_error ret;
    uint64_t grant_w = mds_set_w;
    uint64_t grant_x = mds_set_x;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if ((mds_r == NULL) || (mds_w == NULL) || (mds_x == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /*
     * The three permissions share one set of constraints, so validate their
     * union once. It reads SRCMD_EN(rrid) a single time instead of once per
     * permission, and leaves the IOPMP untouched if any of them is rejected.
     */
    ret = sps_check(iopmp, rrid,
                    mds_set_r | mds_set_w | mds_set_x,
                    mds_clr_r | mds_clr_w | mds_clr_x);
    if (ret != IOPMP_OK) {
        return ret;
    }

    /* After a mismatch, still clear permissions but grant no new ones */
    if (sps_apply(iopmp, rrid, mds_set_r, mds_clr_r, mds_r,
                  IOPMP_SPS_PERM_R) != IOPMP_OK) {
        ret = IOPMP_ERR_ILLEGAL_VALUE;
        grant_w = 0U;
        grant_x = 0U;
    }
    if (sps_apply(iopmp, rrid, grant_w, mds_clr_w, mds_w,
                  IOPMP_SPS_PERM_W) != IOPMP_OK) {
        ret = IOPMP_ERR_ILLEGAL_VALUE;
        grant_x = 0U;
    }
    if (sps_apply(iopmp, rrid, grant_x, mds_clr_x, mds_x,
                  IOPMP_SPS_PERM_X) != IOPMP_OK) {
        ret = IOPMP_ERR_ILLEGAL_VALUE;
    }

    return ret;
}

enum iopmp_error iopmp_sps_get_rrid_md_rwx(IOPMP_t *iopmp, uint32_t rrid,
                                           uint64_t *mds_r, uint64_t *mds_w,
                                           uint64_t *mds_x)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!iopmp_get_support_sps(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    ret = sps_get(iopmp, rrid, mds_r, IOPMP_SPS_PERM_R);
    if (ret != IOPMP_OK) {
        return ret;
    }

    ret = sps_get(iopmp, rrid, mds_w, IOPMP_SPS_PERM_W);
    if (ret != IOPMP_OK) {
        return ret;
    }

    return sps_get(iopmp, rrid, mds_x, IOPMP_SPS_PERM_X);
}

/* The only operation with more than one implementation, and the only one
 * called for every MD in a loop, so the choice is resolved here once */
static void read_md_entry_top(IOPMP_t *iopmp, uint32_t mdidx,
                              uint32_t *entry_top)
{
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_md_entry_top != NULL)) {
        iopmp->ops_override->get_md_entry_top(iopmp, mdidx, entry_top);
    } else if (iopmp->mdcfg_fmt == IOPMP_MDCFG_FMT_0) {
        mdcfg_fmt_0_get_md_entry_top(iopmp, mdidx, entry_top);
    } else {
        mdcfg_fmt_1_2_get_md_entry_top(iopmp, mdidx, entry_top);
    }
}

/* Fill the MDCFG cache from the IOPMP, through the override if any */
static void cache_mdcfg_table(IOPMP_t *iopmp)
{
    uint32_t entry_top;

    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_0) {
        return;
    }

    for (uint32_t m = 0; m < iopmp->md_num; m++) {
        read_md_entry_top(iopmp, m, &entry_top);
        iopmp->mdcfg_t[m] = (uint16_t)entry_top;
    }
}

static void get_md_entry_top(IOPMP_t *iopmp, uint32_t mdidx,
                             uint32_t *entry_top)
{
    if (iopmp->mdcfg_fmt == IOPMP_MDCFG_FMT_0) {
        *entry_top = iopmp->mdcfg_t[mdidx];
        return;
    }
    read_md_entry_top(iopmp, mdidx, entry_top);
}

/* The highest top of MD(0) ~ MD(mdidx - 1), where MD(mdidx) starts */
static uint32_t get_md_entry_base(IOPMP_t *iopmp, uint32_t mdidx)
{
    uint32_t base = 0, top;

    for (uint32_t m = 0; m < mdidx; m++) {
        get_md_entry_top(iopmp, m, &top);
        if (top > base) {
            base = top;
        }
    }

    return base;
}

static inline void get_md_entry_association_nocheck(IOPMP_t *iopmp,
                                                    uint32_t mdidx,
                                                    uint32_t *entry_idx_start,
                                                    uint32_t *num_entry)
{
    uint32_t md_entry_base, md_entry_top;

    md_entry_base = get_md_entry_base(iopmp, mdidx);
    get_md_entry_top(iopmp, mdidx, &md_entry_top);
    /* Indices beyond the entry array select no entry */
    if (md_entry_top > iopmp->entry_num) {
        md_entry_top = iopmp->entry_num;
    }

    *entry_idx_start = md_entry_base;
    /* A top at or below the base leaves MD(mdidx) empty */
    *num_entry = (md_entry_top > md_entry_base) ?
                 (md_entry_top - md_entry_base) : 0U;
}

enum iopmp_error iopmp_get_md_entry_association(IOPMP_t *iopmp, uint32_t mdidx,
                                                uint32_t *entry_idx_start,
                                                uint32_t *num_entry)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if ((entry_idx_start == NULL) || (num_entry == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    get_md_entry_association_nocheck(iopmp, mdidx, entry_idx_start, num_entry);

    return IOPMP_OK;
}

/**
 * \brief Check if given MD(mdidx_start)~MD(mdidx_start + md_num) are valid MDs
 *
 * \retval 1 if MD(mdidx_start) ~ MD(mdidx_start + md_num) are valid MDs
 * \retval 0 if MD(mdidx_start) ~ MD(mdidx_start + md_num) are not valid MDs
 *
 * \note This function avoids unsigned integer overflow
 */
static bool check_md_idx_range(IOPMP_t *iopmp, uint32_t mdidx_start,
                               uint32_t md_num)
{
    return mdidx_start < iopmp->md_num &&
           md_num <= (iopmp->md_num - mdidx_start);
}

/**
 * \brief Check if the range of any MD overlaps the range of a lower MD
 *
 * The range of MD(m) is [tops[m - 1], tops[m]), where tops[-1] is 0. It
 * overlaps the range of a lower MD exactly when it is not empty and begins
 * below the highest top of the lower MDs.
 *
 * \param[in] tops              MDCFG(0).t ~ MDCFG(md_num - 1).t
 * \param[in] md_num            The number of MDs
 *
 * \retval true if the ranges of two MDs overlap
 * \retval false if no ranges overlap
 */
static bool md_ranges_overlap(const uint16_t *tops, uint32_t md_num)
{
    uint32_t base = 0, highest = 0;

    for (uint32_t m = 0; m < md_num; m++) {
        if ((tops[m] > base) && (base < highest)) {
            return true;
        }
        if (tops[m] > highest) {
            highest = tops[m];
        }
        base = tops[m];
    }

    return false;
}

/**
 * \brief Prepare an update of MDCFG(mdidx_start) ~ MDCFG(mdidx_start + md_num - 1)
 *
 * Read the MDCFG table into \p tops, and put the table after the update into
 * \p next_tops. The new tops of the given MDs follow from \p num_entries, and
 * the other MDs keep their tops. A top that MDCFGLCK.f locks below the top of
 * a lower MD is taken as the highest top so far, which keeps the entries of
 * every MD, because software cannot remove such an overlap.
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] mdidx_start       The start index of target MDs
 * \param[in] num_entries       The number of entries of each target MD
 * \param[in] md_num            The number of target MDs
 * \param[out] tops             The current MDCFG(0).t ~ MDCFG(md_num - 1).t
 * \param[out] next_tops        The MDCFG(0).t ~ MDCFG(md_num - 1).t to write
 *
 * \retval IOPMP_OK if the update can be written
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if a new top exceeds the number of entries
 * \retval IOPMP_ERR_NOT_ALLOWED if the ranges of two MDs overlap after the
 *         update
 */
static enum iopmp_error prepare_md_entry_tops(IOPMP_t *iopmp,
                                              uint32_t mdidx_start,
                                              const uint32_t *num_entries,
                                              uint32_t md_num, uint16_t *tops,
                                              uint16_t *next_tops)
{
    uint32_t top;

    for (uint32_t m = 0; m < iopmp->md_num; m++) {
        get_md_entry_top(iopmp, m, &top);
        if ((m > 0U) && (m < iopmp->mdcfglck_f) && (top < tops[m - 1U])) {
            top = tops[m - 1U];
        }
        tops[m] = (uint16_t)top;
        next_tops[m] = tops[m];
    }

    /*
     * Check every top before writing any, so that an error leaves the MDCFG
     * table untouched. Compare against the room left to avoid wrapping
     */
    top = (mdidx_start != 0U) ? tops[mdidx_start - 1U] : 0U;
    for (uint32_t m = 0; m < md_num; m++) {
        if ((top > iopmp->entry_num) ||
            (num_entries[m] > (iopmp->entry_num - top))) {
            return IOPMP_ERR_OUT_OF_BOUNDS;
        }
        top += num_entries[m];
        next_tops[mdidx_start + m] = (uint16_t)top;
    }

    /*
     * An entry in an overlap belongs to the lower-indexed MD only, so it does
     * not apply through the other MD as software probably intended
     */
    if (md_ranges_overlap(next_tops, iopmp->md_num)) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    return IOPMP_OK;
}

/**
 * \brief Write MDCFG(mdidx).t and read it back
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] mdidx             The index of the MD
 * \param[in,out] top           Input the top to write. Output the actual top
 *
 * \retval IOPMP_OK if the actual top is the written one
 * \retval IOPMP_ERR_ILLEGAL_VALUE if the actual top differs
 */
static enum iopmp_error set_md_entry_top(IOPMP_t *iopmp, uint32_t mdidx,
                                         uint16_t *top)
{
    enum iopmp_error ret;
    uint32_t entry_top = *top;

    /* This operation is mandatory for MDCFG_FMT_0 */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_md_entry_top != NULL)) {
        ret = iopmp->ops_override->set_md_entry_top(iopmp, mdidx, &entry_top);
    } else {
        ret = mdcfg_fmt_0_set_md_entry_top(iopmp, mdidx, &entry_top);
    }
    *top = (uint16_t)entry_top;
    /* MDCFG.t is WARL, so cache what the IOPMP holds */
    iopmp->mdcfg_t[mdidx] = *top;

    return ret;
}

/**
 * \brief Write MDCFG(mdidx_start) ~ MDCFG(mdidx_start + md_num - 1) so that no
 *        ranges overlap in between
 *
 * Only the MDs whose tops change are written, each once. If no ranges overlap
 * before the update, the order below keeps every intermediate table free of
 * overlaps:
 *
 * 1. From the lowest index up, every top that goes down, and every top that
 *    goes up from below the top of a lower MD. Such an MD, like MD(3) and
 *    MD(4) in {30, 40, 50, 0, 0}, owns no entry and takes its lower bound
 *    from the MD before it, which is written first.
 * 2. From the highest index down, every other top that goes up.
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] mdidx_start       The start index of target MDs
 * \param[in] md_num            The number of target MDs, at least 1
 * \param[in,out] tops          Input the current MDCFG table. Output the
 *                              actual MDCFG table
 * \param[in] next_tops         The MDCFG table to write
 *
 * \retval IOPMP_OK if every write succeeds
 * \retval IOPMP_ERR_ILLEGAL_VALUE if an MD reads back a different top. No later
 *         MD is written
 */
static enum iopmp_error write_md_entry_tops(IOPMP_t *iopmp,
                                            uint32_t mdidx_start,
                                            uint32_t md_num, uint16_t *tops,
                                            const uint16_t *next_tops)
{
    enum iopmp_error ret;
    uint32_t mdidx_end = mdidx_start + md_num - 1U;
    uint32_t highest = get_md_entry_base(iopmp, mdidx_start);
    bool below;
    uint32_t m;

    for (m = mdidx_start; m <= mdidx_end; m++) {
        below = (tops[m] < highest);
        if (!below) {
            highest = tops[m];
        }
        if ((next_tops[m] < tops[m]) || (below && (next_tops[m] > tops[m]))) {
            tops[m] = next_tops[m];
            ret = set_md_entry_top(iopmp, m, &tops[m]);
            if (ret != IOPMP_OK) {
                return ret;
            }
        }
    }

    for (m = mdidx_end + 1U; m > mdidx_start; m--) {
        if (next_tops[m - 1U] > tops[m - 1U]) {
            tops[m - 1U] = next_tops[m - 1U];
            ret = set_md_entry_top(iopmp, m - 1U, &tops[m - 1U]);
            if (ret != IOPMP_OK) {
                return ret;
            }
        }
    }

    return IOPMP_OK;
}

/**
 * \brief Check the arguments of an update of the MD/entry association
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] mdidx_start       The start index of target MDs
 * \param[in] num_entries       The number of entries of each target MD
 * \param[in] md_num            The number of target MDs
 *
 * \retval IOPMP_OK if the arguments are valid
 * \retval IOPMP_ERR_NOT_ALLOWED if \p iopmp MDCFG format is not 0
 * \retval IOPMP_ERR_INVALID_PARAMETER if given \p num_entries is NULL
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if given \p mdidx_start or \p md_num is out
 *         of bounds
 * \retval IOPMP_ERR_REG_IS_LOCKED if MDCFG of given \p mdidx_start has been
 *         locked by MDCFGLCK.f
 */
static enum iopmp_error check_md_entry_update(IOPMP_t *iopmp,
                                              uint32_t mdidx_start,
                                              const uint32_t *num_entries,
                                              uint32_t md_num)
{
    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_0) {
        return IOPMP_ERR_NOT_ALLOWED;   /* Must call iopmp_set_md_entry_num() */
    }

    if (num_entries == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (!check_md_idx_range(iopmp, mdidx_start, md_num)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Check if MDCFG(mdidx) has been locked by MDCFGLCK.f */
    if (mdidx_start < iopmp->mdcfglck_f) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_md_entry_association_multi(IOPMP_t *iopmp,
                                                      uint32_t mdidx_start,
                                                      uint32_t *num_entries,
                                                      uint32_t md_num)
{
    enum iopmp_error ret;
    uint32_t base, this_top;
    uint16_t tops[IOPMP_MD_NUM_MAX];
    uint16_t next_tops[IOPMP_MD_NUM_MAX];

    iopmp_assert(iopmp_is_initialized(iopmp));

    ret = check_md_entry_update(iopmp, mdidx_start, num_entries, md_num);
    if ((ret != IOPMP_OK) || (md_num == 0U)) {
        return ret;
    }

    ret = prepare_md_entry_tops(iopmp, mdidx_start, num_entries, md_num, tops,
                                next_tops);
    if (ret != IOPMP_OK) {
        return ret;
    }

    ret = write_md_entry_tops(iopmp, mdidx_start, md_num, tops, next_tops);

    /* Return the actual number of entries of every target MD */
    base = get_md_entry_base(iopmp, mdidx_start);
    for (uint32_t m = 0; m < md_num; m++) {
        this_top = tops[mdidx_start + m];
        num_entries[m] = (this_top > base) ? (this_top - base) : 0U;
        if (this_top > base) {
            base = this_top;
        }
    }

    return ret;
}

enum iopmp_error
iopmp_get_md_entry_association_affected_mds(IOPMP_t *iopmp,
                                            uint32_t mdidx_start,
                                            const uint32_t *num_entries,
                                            uint32_t md_num, uint64_t *mds)
{
    enum iopmp_error ret;
    uint32_t highest = 0, next_highest = 0;
    uint16_t tops[IOPMP_MD_NUM_MAX];
    uint16_t next_tops[IOPMP_MD_NUM_MAX];

    iopmp_assert(iopmp_is_initialized(iopmp));

    ret = check_md_entry_update(iopmp, mdidx_start, num_entries, md_num);
    if (ret != IOPMP_OK) {
        return ret;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *mds = 0;
    if (md_num == 0U) {
        return IOPMP_OK;
    }

    ret = prepare_md_entry_tops(iopmp, mdidx_start, num_entries, md_num, tops,
                                next_tops);
    if (ret != IOPMP_OK) {
        return ret;
    }

    /* Without the guarantee of the write order, any MD can be affected */
    if (md_ranges_overlap(tops, iopmp->md_num)) {
        *mds = ((uint64_t)1U << iopmp->md_num) - 1U;
        return IOPMP_OK;
    }

    /*
     * The entries of MD(m) end at the highest top of MD(0) ~ MD(m), so MD(m)
     * and MD(m+1) change if it changes
     */
    for (uint32_t m = 0; m < mdidx_start + md_num; m++) {
        if (tops[m] > highest) {
            highest = tops[m];
        }
        if (next_tops[m] > next_highest) {
            next_highest = next_tops[m];
        }
        if ((m >= mdidx_start) && (highest != next_highest)) {
            *mds |= (uint64_t)1U << m;
            if ((m + 1U) < iopmp->md_num) {
                *mds |= (uint64_t)1U << (m + 1U);
            }
        }
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_get_md_entry_num(IOPMP_t *iopmp, uint32_t *md_entry_num)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!is_k_model(iopmp)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (md_entry_num == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    *md_entry_num = iopmp->md_entry_num;

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_md_entry_num(IOPMP_t *iopmp, uint32_t *md_entry_num)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (iopmp->mdcfg_fmt != IOPMP_MDCFG_FMT_2) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    if (md_entry_num == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (iopmp->md_entry_num == *md_entry_num) {
        return IOPMP_OK;
    }

    /* HWCFG3.md_entry_num is locked if HWCFG0.enable is 1 */
    if (iopmp->enable == 1U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* HWCFG3.md_entry_num is bits 10:4 of the register */
    if (*md_entry_num > MAX_MD_ENTRY_NUM) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Try to write new md_entry_num into IOPMP */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_md_entry_num != NULL)) {
        ret = iopmp->ops_override->set_md_entry_num(iopmp, md_entry_num);
    } else {
        ret = mdcfg_fmt_2_set_md_entry_num(iopmp, md_entry_num);
    }
    iopmp->md_entry_num = (uint8_t)*md_entry_num;   /* Update local cache */

    return ret;
}

/**
 * \brief Encode IOPMP NAPOT entry from given memory region and flags
 *
 * \param[out] entry            The entry to be output
 * \param[in] addr              Address of the memory region
 * \param[in] size              Size of the memory region
 * \param[in] hw_flags          HW flags of the entry for this memory region
 * \param[in] sw_flags          SW flags of the entry for this memory region
 * \param[in] private_data      Private data that can be used in specific model
 *
 * \return 1
 */
static uint32_t encode_entry_pow2(struct iopmp_entry *entry,
                                  uint64_t addr, uint64_t size,
                                  uint32_t hw_flags, uint32_t sw_flags,
                                  uint64_t private_data)
{
    /* Encode entry_cfg */
    uint32_t match;

    if ((sw_flags & IOPMP_ENTRY_FORCE_OFF) != 0U) {
        match = IOPMP_ENTRY_A_OFF;
    } else {
        match = (size == 4U) ? IOPMP_ENTRY_A_NA4 : IOPMP_ENTRY_A_NAPOT;
    }

    uint32_t entry_cfg = (hw_flags | match);

    /* Encode entry_addr */
    uint64_t mask =
        ((uint64_t)1 << ((uint32_t)iopmp_ctzll(size) - IOPMP_ADDR_SHIFT)) - 1U;
    uint64_t entry_addr = ((addr >> IOPMP_ADDR_SHIFT) & ~mask) | (mask >> 1);

    entry->cfg = entry_cfg;
    entry->addr = entry_addr;
    entry->prient_flag =
        ((sw_flags & IOPMP_ENTRY_PRIO) != 0U) ? IOPMP_PRIENT_PRIORITY :
        ((sw_flags & IOPMP_ENTRY_NON_PRIO) != 0U) ? IOPMP_PRIENT_NON_PRIORITY :
        IOPMP_PRIENT_ANY;
    entry->private_data = private_data;

    return 1U;
}

/**
 * \brief Encode IOPMP TOR entries from given memory region and flags
 *
 * \param[out] entries          The array of entry to be output
 * \param[in] addr              Address of the memory region
 * \param[in] size              Size of the memory region
 * \param[in] hw_flags          HW flags of the entry for this memory region
 * \param[in] sw_flags          SW flags of the entry for this memory region
 * \param[in] private_data      Private data that can be used in specific model
 *
 * \retval 1 if successes and the memory region is encoded as first TOR entry
 * \retval 2 if successes and the memory region is encoded as two TOR entries
 */
static uint32_t encode_entry_tor(struct iopmp_entry *entries,
                                 uint64_t addr, uint64_t size,
                                 uint32_t hw_flags, uint32_t sw_flags,
                                 uint64_t private_data)
{
    uint32_t entry_cfg0;
    uint32_t entry_cfg1;
    uint64_t entry_addr0;
    uint64_t entry_addr1;

    entry_cfg0 = entry_cfg1 = hw_flags;
    if ((sw_flags & IOPMP_ENTRY_FIRST_TOR) != 0U) {
        entry_cfg0 |= IOPMP_ENTRY_A_TOR;
        entry_addr0 = (addr >> IOPMP_ADDR_SHIFT) + (size >> IOPMP_ADDR_SHIFT);

        entries[0].cfg  = entry_cfg0;
        entries[0].addr = entry_addr0;
        entries[0].prient_flag =
            ((sw_flags & IOPMP_ENTRY_PRIO) != 0U) ? IOPMP_PRIENT_PRIORITY :
            ((sw_flags & IOPMP_ENTRY_NON_PRIO) != 0U) ?
                IOPMP_PRIENT_NON_PRIORITY : IOPMP_PRIENT_ANY;
        entries[0].private_data = private_data;

        return 1U;
    }

    entry_cfg0 |= IOPMP_ENTRY_A_OFF;
    entry_cfg1 |= ((sw_flags & IOPMP_ENTRY_FORCE_OFF) != 0U) ?
                  IOPMP_ENTRY_A_OFF : IOPMP_ENTRY_A_TOR;
    entry_addr0 = addr >> IOPMP_ADDR_SHIFT;
    entry_addr1 = (addr >> IOPMP_ADDR_SHIFT) + (size >> IOPMP_ADDR_SHIFT);

    entries[0].cfg  = entry_cfg0;
    entries[0].addr = entry_addr0;
    /* The OFF base matches nothing, so its priority has no effect */
    entries[0].prient_flag = IOPMP_PRIENT_ANY;
    entries[0].private_data = private_data;
    entries[1].cfg  = entry_cfg1;
    entries[1].addr = entry_addr1;
    entries[1].prient_flag =
        ((sw_flags & IOPMP_ENTRY_PRIO) != 0U) ? IOPMP_PRIENT_PRIORITY :
        ((sw_flags & IOPMP_ENTRY_NON_PRIO) != 0U) ? IOPMP_PRIENT_NON_PRIORITY :
        IOPMP_PRIENT_ANY;
    entries[1].private_data = private_data;

    return 2U;
}

/**
 * \brief Check if given value is power of 2
 *
 * \param[in] val               The value to be checked
 *
 * \retval 1 if it is power of 2
 * \retval 0 if it is not power of 2
 */
static inline bool ispow2(uint64_t val)
{
    return (val != 0U) && ((val & (val - 1U)) == 0U);
}

/**
 * \brief Check if given memory region is NAPOT
 *
 * \param[in] addr              The base address of the memory region
 * \param[in] size              The size(in bytes) of the memory region
 *
 * \retval 1 if it is NAPOT
 * \retval 0 if it is not NAPOT
 */
static inline bool is_napot(uint64_t addr, uint64_t size)
{
    uint64_t max_size;

    iopmp_assert(size >= 4U);

    if (ispow2(size) == false) {
        return false;
    }

    if (addr == 0U) {
        max_size = UINT64_MAX;
    } else {
        max_size = addr & -addr;
    }

    return size <= max_size;
}

enum iopmp_error iopmp_encode_entry(IOPMP_t *iopmp, struct iopmp_entry *entries,
                                    uint32_t num_entry, uint64_t addr,
                                    uint64_t size, uint32_t flags,
                                    uint64_t private_data,
                                    uint32_t *num_encoded)
{
    uint32_t hw_flags, sw_flags;
    uint64_t top;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if ((entries == NULL) || (num_entry == 0U) || (num_encoded == NULL)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (size == 0U) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (iopmp->granularity == 0U) {
        return IOPMP_ERR_NOT_AVAILABLE;
    }

    if ((IS_ALIGNED(addr, iopmp->granularity) == 0U) ||
        (IS_ALIGNED(size, iopmp->granularity) == 0U)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if ((addr >> IOPMP_ADDR_SHIFT) > iopmp->entry_addr_bits) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    hw_flags = flags & (IOPMP_ENTRY_RWX | IOPMP_ENTRY_SIE_MASK |
                        IOPMP_ENTRY_SEE_MASK);
    sw_flags = flags & IOPMP_ENTRY_SW_FLAGS_MASK;
    if ((iopmp->peis == 0U) && ((hw_flags & IOPMP_ENTRY_SIE_MASK) != 0U)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }
    if ((iopmp->pees == 0U) && ((hw_flags & IOPMP_ENTRY_SEE_MASK) != 0U)) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (((sw_flags & IOPMP_ENTRY_FORCE_OFF) != 0U) &&
        ((sw_flags & (IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_FORCE_TOR)) != 0U)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* NA4 or NAPOT region */
    if (is_napot(addr, size) && ((sw_flags & IOPMP_ENTRY_FORCE_TOR) == 0U)) {
        *num_encoded = encode_entry_pow2(entries, addr, size, hw_flags,
                                         sw_flags, private_data);
        return IOPMP_OK;
    }

    /* TOR region */
    if (iopmp->tor_en == 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    if (((sw_flags & IOPMP_ENTRY_FIRST_TOR) == 0U) && (num_entry < 2U)) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    /* The lower bound of TOR entry 0 must be 0 */
    if ((((sw_flags & IOPMP_ENTRY_FIRST_TOR) != 0U)) && (addr != 0U)) {
        return IOPMP_ERR_NOT_ALLOWED;
    }

    /* The TOR top may be 2^64 at most, and must fit in ENTRY_ADDR(H) */
    top = (addr >> IOPMP_ADDR_SHIFT) + (size >> IOPMP_ADDR_SHIFT);
    if ((top > ((uint64_t)1 << (64U - IOPMP_ADDR_SHIFT))) ||
        (top > iopmp->entry_addr_bits)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    *num_encoded = encode_entry_tor(entries, addr, size, hw_flags, sw_flags,
                                    private_data);
    return IOPMP_OK;
}

/**
 * \brief Sanity check on priority of entries
 *
 * \param[in] iopmp             The IOPMP instance
 * \param[in] entry_array       The array of entries
 * \param[in] idx_start         The global start index of target entries
 * \param[in] num_entry         The number of entries to be checked
 *
 * \retval 1 on success
 * \retval 0 on error
 */
static bool check_entry_priority(IOPMP_t *iopmp,
                                 const struct iopmp_entry *entry_array,
                                 uint32_t idx_start, uint32_t num_entry)
{
    uint32_t num_prient;

    num_prient = iopmp_get_prio_entry_num(iopmp);
    /*
     * Assume IOPMP has N entries.
     * The priority entries are indexed from 0 ~ (num_prient - 1).
     * The non-priority entries are indexed from num_prient ~ (N - 1).
     */
    for (uint32_t i = 0; i < num_entry; i++) {
        switch (entry_array[i].prient_flag) {
        case IOPMP_PRIENT_ANY:
            break;
        case IOPMP_PRIENT_PRIORITY:
            if ((idx_start + i) >= num_prient) {
                return false;
            }
            break;
        case IOPMP_PRIENT_NON_PRIORITY:
            if ((idx_start + i) < num_prient) {
                return false;
            }
            break;
        default:    /* GCOV_EXCL_LINE */
            break;  /* GCOV_EXCL_LINE */
        }
    }

    return true;
}

/**
 * \brief Check if given ENTRY(idx_start) ~ ENTRY(idx_start + num_entry) are
 * valid entries
 *
 * \retval 1 if ENTRY(idx_start) ~ ENTRY(idx_start + num_entry) are valid
 * \retval 0 if ENTRY(idx_start) ~ ENTRY(idx_start + num_entry) are not valid
 *
 * \note This function avoids unsigned integer overflow
 */
static bool check_entry_idx_range(IOPMP_t *iopmp, uint32_t idx_start,
                                  uint32_t num_entry)
{
    return idx_start < iopmp->entry_num &&
           num_entry <= (iopmp->entry_num - idx_start);
}

/**
 * \brief Check everything iopmp_set_entries() refuses a range for
 *
 * \param[in] iopmp             The IOPMP instance to be written
 * \param[in] entry_array       The pointer to the entry array
 * \param[in] idx_start         The global index of the first entry
 * \param[in] num_entry         The number of entries to be written
 *
 * \retval IOPMP_OK if the range can be written
 * \retval IOPMP_ERR_INVALID_PARAMETER if \p entry_array is NULL,
 *         \p num_entry is zero, or an entry sets an ENTRY_CFG bit the IOPMP
 *         does not implement
 * \retval IOPMP_ERR_OUT_OF_BOUNDS if the range exceeds the implemented
 *         entries
 * \retval IOPMP_ERR_INVALID_PRIORITY if an entry is on the wrong side of
 *         HWCFG2.prio_entry
 * \retval IOPMP_ERR_REG_IS_LOCKED if an entry has been locked by ENTRYLCK.f
 *
 * \note Separate from the write so that a caller with more to write, such as
 *       iopmp_set_entries_with_md_permission(), can refuse the whole range
 *       before it writes any part of it
 */
static enum iopmp_error check_set_entries(
    IOPMP_t *iopmp, const struct iopmp_entry *entry_array,
    uint32_t idx_start, uint32_t num_entry)
{
    uint32_t implemented = IOPMP_ENTRY_RWX | IOPMP_ENTRY_A_MASK;

    if ((entry_array == NULL) || (num_entry == 0U)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (!check_entry_idx_range(iopmp, idx_start, num_entry)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Sanity check priority entries */
    if (!check_entry_priority(iopmp, entry_array, idx_start, num_entry)) {
        return IOPMP_ERR_INVALID_PRIORITY;
    }

    /* Check if desired entries have been locked by ENTRYLCK.f */
    if (idx_start < iopmp->entrylck_f) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /* ENTRY_CFG bits that are not implemented must be zero on write */
    if (iopmp->peis == 1U) {
        implemented |= IOPMP_ENTRY_SIE_MASK;
    }
    if (iopmp->pees == 1U) {
        implemented |= IOPMP_ENTRY_SEE_MASK;
    }
    for (uint32_t i = 0; i < num_entry; i++) {
        if ((entry_array[i].cfg & ~implemented) != 0U) {
            return IOPMP_ERR_INVALID_PARAMETER;
        }
    }

    return IOPMP_OK;
}

/**
 * \brief Write IOPMP entries without checking the range first
 *
 * \param[in] iopmp             The IOPMP instance to be written
 * \param[in] entry_array       The pointer to the entry array
 * \param[in] idx_start         The global index of the first entry
 * \param[in] num_entry         The number of entries to be written
 *
 * \retval IOPMP_OK if successes
 * \retval IOPMP_ERR_ILLEGAL_VALUE if a written entry does not match the
 *         actual value
 *
 * \note The caller has to have passed the range through check_set_entries()
 *       already.
 */
static enum iopmp_error set_entries_nocheck(
    IOPMP_t *iopmp, const struct iopmp_entry *entry_array,
    uint32_t idx_start, uint32_t num_entry)
{
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->set_entries != NULL)) {
        return iopmp->ops_override->set_entries(iopmp, entry_array,
                                                idx_start, num_entry);
    } else {
        return generic_set_entries(iopmp, entry_array, idx_start, num_entry);
    }
}

enum iopmp_error iopmp_set_entries(IOPMP_t *iopmp,
                                   const struct iopmp_entry *entry_array,
                                   uint32_t idx_start, uint32_t num_entry)
{
    enum iopmp_error ret;

    iopmp_assert(iopmp_is_initialized(iopmp));

    ret = check_set_entries(iopmp, entry_array, idx_start, num_entry);
    if (ret != IOPMP_OK) {
        return ret;
    }

    return set_entries_nocheck(iopmp, entry_array, idx_start, num_entry);
}

enum iopmp_error iopmp_set_entries_with_md_permission(
    IOPMP_t *iopmp, const struct iopmp_entry *entry_array,
    uint32_t idx_start, uint32_t num_entry)
{
    enum iopmp_error ret;
    uint64_t md_mask;

    iopmp_assert(iopmp_is_initialized(iopmp));

    /* Only K=1 gives every entry a MD whose SRCMD_PERM(H) it can carry */
    if (!is_k_model(iopmp) || iopmp->srcmd_fmt != IOPMP_SRCMD_FMT_2 ||
        iopmp->md_entry_num != 0U) {
        return IOPMP_ERR_NOT_SUPPORTED;
    }

    /*
     * Nothing may be written until every rule both halves apply has passed.
     * Otherwise a range that iopmp_set_entries() goes on to refuse would have
     * left SRCMD_PERM(H) granting permissions on entries never written.
     */
    ret = check_set_entries(iopmp, entry_array, idx_start, num_entry);
    if (ret != IOPMP_OK) {
        return ret;
    }

    /* Entry i is the only entry of MD i, so it needs a MD to belong to */
    if (idx_start + num_entry > iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    for (uint32_t i = 0; i < num_entry; i++) {
        if (!check_srcmd_perm_rrid(iopmp, entry_array[i].private_data)) {
            return IOPMP_ERR_OUT_OF_BOUNDS;
        }
    }

    /* MDLCK locks the SRCMD_PERM(H) of a MD */
    md_mask = (((uint64_t)1 << num_entry) - 1U) << idx_start;
    if ((iopmp->mdlck_md & md_mask) != 0U) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    /*
     * SRCMD_PERM(H) is WARL, so any write may fail. Revoke what the new value
     * lacks, write the entries, then grant, so that a new permission never
     * applies to an old region
     */
    for (uint32_t i = 0; i < num_entry; i++) {
        IOPMP_SRCMD_PERM_CFG_t cfg;

        IOPMP_SRCMD_PERM_CFG_SET_DIRECT(&cfg, ~entry_array[i].private_data,
                                        0U);
        ret = set_md_permission_multi_nocheck(iopmp, idx_start + i, &cfg);
        if (ret != IOPMP_OK) {
            return ret;
        }
    }

    ret = set_entries_nocheck(iopmp, entry_array, idx_start, num_entry);
    if (ret != IOPMP_OK) {
        return ret;
    }

    for (uint32_t i = 0; i < num_entry; i++) {
        IOPMP_SRCMD_PERM_CFG_t cfg;

        IOPMP_SRCMD_PERM_CFG_SET_DIRECT(&cfg, UINT64_MAX,
                                        entry_array[i].private_data);
        ret = set_md_permission_multi_nocheck(iopmp, idx_start + i, &cfg);
        if (ret != IOPMP_OK) {
            return ret;
        }
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_set_entries_to_md(IOPMP_t *iopmp, uint32_t mdidx,
                                         const struct iopmp_entry *entry_array,
                                         uint32_t idx_start,
                                         uint32_t num_entry)
{
    uint32_t md_entry_idx_start, md_num_entry;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Get start index and number of entries this MD has */
    get_md_entry_association_nocheck(iopmp, mdidx, &md_entry_idx_start,
                                     &md_num_entry);

    if ((idx_start >= md_num_entry) ||
        (num_entry > (md_num_entry - idx_start))) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    return iopmp_set_entries(iopmp, entry_array, md_entry_idx_start + idx_start,
                             num_entry);
}

enum iopmp_error iopmp_get_entries(IOPMP_t *iopmp,
                                   struct iopmp_entry *entry_array,
                                   uint32_t idx_start, uint32_t num_entry)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if ((entry_array == NULL) || (num_entry == 0U)) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    if (!check_entry_idx_range(iopmp, idx_start, num_entry)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* The setters read these, but get_entries may have nothing to set */
    for (uint32_t i = 0; i < num_entry; i++) {
        entry_array[i].prient_flag = IOPMP_PRIENT_ANY;
        entry_array[i].private_data = 0U;
    }

    /* Read IOPMP entries from IOPMP registers */
    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->get_entries != NULL)) {
        iopmp->ops_override->get_entries(iopmp, entry_array, idx_start,
                                         num_entry);
    } else {
        generic_get_entries(iopmp, entry_array, idx_start, num_entry);
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_get_entries_from_md(IOPMP_t *iopmp, uint32_t mdidx,
                                           struct iopmp_entry *entry_array,
                                           uint32_t idx_start,
                                           uint32_t num_entry)
{
    uint32_t md_entry_idx_start, md_num_entry;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Get start index and number of entries this MD has */
    get_md_entry_association_nocheck(iopmp, mdidx, &md_entry_idx_start,
                                     &md_num_entry);

    if ((idx_start >= md_num_entry) ||
        (num_entry > (md_num_entry - idx_start))) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    return iopmp_get_entries(iopmp, entry_array, md_entry_idx_start + idx_start,
                             num_entry);
}

enum iopmp_error iopmp_clear_entries(IOPMP_t *iopmp, uint32_t idx_start,
                                     uint32_t num_entry)
{
    iopmp_assert(iopmp_is_initialized(iopmp));

    if (num_entry == 0U) {
        return IOPMP_OK;
    }

    if (num_entry > iopmp->entry_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (!check_entry_idx_range(iopmp, idx_start, num_entry)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Check if desired entries have been locked by ENTRYLCK.f */
    if (idx_start < iopmp->entrylck_f) {
        return IOPMP_ERR_REG_IS_LOCKED;
    }

    if ((iopmp->ops_override != NULL) &&
        (iopmp->ops_override->clear_entries != NULL)) {
        iopmp->ops_override->clear_entries(iopmp, idx_start, num_entry);
    } else {
        generic_clear_entries(iopmp, idx_start, num_entry);
    }

    return IOPMP_OK;
}

enum iopmp_error iopmp_clear_entries_in_md(IOPMP_t *iopmp, uint32_t mdidx)
{
    uint32_t md_entry_idx_start, md_num_entry;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (mdidx >= iopmp->md_num) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    /* Get start index and number of entries this MD has */
    get_md_entry_association_nocheck(iopmp, mdidx, &md_entry_idx_start,
                                     &md_num_entry);

    return iopmp_clear_entries(iopmp, md_entry_idx_start, md_num_entry);
}

enum iopmp_error iopmp_entries_get_belong_md(IOPMP_t *iopmp, uint32_t idx_start,
                                             uint32_t num_entry, uint64_t *mds)
{
    uint32_t idx_end, md_base, md_top;
    uint64_t mds_req;

    iopmp_assert(iopmp_is_initialized(iopmp));

    if (!check_entry_idx_range(iopmp, idx_start, num_entry)) {
        return IOPMP_ERR_OUT_OF_BOUNDS;
    }

    if (mds == NULL) {
        return IOPMP_ERR_INVALID_PARAMETER;
    }

    /* An empty index range belongs to no MD */
    if (num_entry == 0U) {
        *mds = 0;
        return IOPMP_OK;
    }

    idx_end = idx_start + num_entry;
    md_base = 0;
    mds_req = 0;
    /* MD(m) owns [md_base, md_top), where md_base is the highest lower top */
    for (uint32_t m = 0; m < iopmp->md_num; m++) {
        get_md_entry_top(iopmp, m, &md_top);
        if (md_top > md_base) {
            if ((md_base < idx_end) && (idx_start < md_top)) {
                mds_req |= (uint64_t)1 << m;
            }
            md_base = md_top;
        }
    }

    *mds = mds_req;
    return IOPMP_OK;
}
