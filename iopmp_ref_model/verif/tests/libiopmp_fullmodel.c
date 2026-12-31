#include "iopmp.h"
#include "config.h"
#include "test_utils.h"

#include "libiopmp.h"
#include "libiopmp_def.h"

// Declarations
iopmp_trans_req_t iopmp_trans_req;
iopmp_trans_rsp_t iopmp_trans_rsp;
err_info_t err_info_temp;

// Create IOPMP instance
iopmp_dev_t iopmp_dev = {0};
iopmp_cfg_t cfg = {0};
uint8_t intrpt;

/* MDCFG writes that io_write32() records while mdcfg_log_on is set */
#define MDCFG_LOG_MAX       (2 * IOPMP_MAX_MD_NUM)
static bool mdcfg_log_on;
static uint32_t mdcfg_log_len;
static uint32_t mdcfg_log_md[MDCFG_LOG_MAX];
static uint32_t mdcfg_log_top[MDCFG_LOG_MAX];

static void mdcfg_log_start(void)
{
    mdcfg_log_len = 0;
    mdcfg_log_on = true;
}

/* Writes to this address that io_write32() counts */
static uintptr_t watch_addr = UINTPTR_MAX;
static uint32_t watch_hits;

/* Bits that io_write32() clears in writes to this address, as if hardwired */
static uintptr_t hardwire_addr = UINTPTR_MAX;
static uint32_t hardwire_zero_bits;

/* Override libiopmp IO functions */
uint32_t io_read32(uintptr_t addr)
{
    return read_register(&iopmp_dev, addr, 4);
}

void io_write32(uintptr_t addr, uint32_t val)
{
    if (addr == watch_addr)
        watch_hits++;
    if (addr == hardwire_addr)
        val &= ~hardwire_zero_bits;
    if (mdcfg_log_on && (addr >= MDCFG_TABLE_BASE_OFFSET) &&
        (addr < MDCFG_TABLE_BASE_OFFSET + (4 * IOPMP_MAX_MD_NUM)) &&
        (mdcfg_log_len < MDCFG_LOG_MAX)) {
        mdcfg_log_md[mdcfg_log_len] = (addr - MDCFG_TABLE_BASE_OFFSET) / 4;
        mdcfg_log_top[mdcfg_log_len] = val & 0xFFFF;
        mdcfg_log_len++;
    }
    return write_register(&iopmp_dev, addr, val, 4);
}

/* Reset the reference model with @cfg, then initialize @iopmp on top of it.
 * Returns IOPMP_ERR_NOT_AVAILABLE if @cfg is an illegal configuration, so that
 * one never leaves the model silently holding its previous state. */
static enum iopmp_error libiopmp_setup(IOPMP_t *iopmp, iopmp_cfg_t *cfg)
{
    if (reset_iopmp(&iopmp_dev, cfg) != 0)
        return IOPMP_ERR_NOT_AVAILABLE;

    memset(iopmp, 0, sizeof(*iopmp));
    return iopmp_init(iopmp, 0, cfg->srcmd_fmt, cfg->mdcfg_fmt,
                      IOPMP_IMPID_NOT_SPECIFIED);
}

#if (SRC_ENFORCEMENT_EN == 0)
/* A per-instance generic override, for the two-instance dispatch test. Only
 * set_global_intr is filled in, so every other operation has to fall back. */
static int fake_set_global_intr_hits;

static enum iopmp_error fake_set_global_intr(IOPMP_t *iopmp, bool *enable)
{
    (void)iopmp;
    (void)enable;
    fake_set_global_intr_hits++;
    return IOPMP_OK;
}

static int fake_invalidate_error_hits;

static void fake_invalidate_error(IOPMP_t *iopmp)
{
    (void)iopmp;
    fake_invalidate_error_hits++;
}

/* Calls that polled a resume ([0]) and a stall ([1]) */
static int fake_poll_mdstall_hits[2];

static bool fake_poll_mdstall(IOPMP_t *iopmp, bool polling,
                              bool stall_or_resume)
{
    (void)iopmp;
    (void)polling;
    fake_poll_mdstall_hits[stall_or_resume]++;
    return true;
}

static int fake_resume_transactions_hits;

static enum iopmp_error fake_resume_transactions(IOPMP_t *iopmp, bool polling)
{
    (void)iopmp;
    (void)polling;
    fake_resume_transactions_hits++;
    return IOPMP_OK;
}

static enum iopmp_error fake_failed_resume(IOPMP_t *iopmp, bool polling)
{
    (void)iopmp;
    (void)polling;
    return IOPMP_ERR_ILLEGAL_VALUE;
}

static struct iopmp_operations_override fake_ops_override = {
    .set_global_intr = fake_set_global_intr,
    .invalidate_error = fake_invalidate_error,
};
#endif

#define CFG_MD_NUM          63
#define CFG_ENTRY_NUM       512
#define CFG_RRID_NUM        64
// Entries handed to each MD when the whole MDCFG table is programmed
#define ENTRY_PER_MD        8

/* Program MDCFG(0) ~ MDCFG(CFG_MD_NUM-1) so that every MD owns ENTRY_PER_MD
 * entries. Returns 0 on success. */
static int program_full_mdcfg_table(IOPMP_t *iopmp)
{
    uint32_t num_entries[CFG_MD_NUM];

    for (int m = 0; m < CFG_MD_NUM; m++)
        num_entries[m] = ENTRY_PER_MD;

    if (iopmp_set_md_entry_association_multi(iopmp, 0, num_entries,
                                             CFG_MD_NUM) != IOPMP_OK)
        return -1;

    for (int m = 0; m < CFG_MD_NUM; m++) {
        if (num_entries[m] != ENTRY_PER_MD)
            return -1;
    }

    return 0;
}

static enum iopmp_error libiopmp_setup_preinit_mdcfg(IOPMP_t *iopmp,
                                                     const uint32_t *tops,
                                                     uint32_t n)
{
    for (uint32_t m = 0; m < n; m++)
        write_register(&iopmp_dev, MDCFG_TABLE_BASE_OFFSET + (m * 4), tops[m], 4);

    memset(iopmp, 0, sizeof(*iopmp));
    return iopmp_init(iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                      IOPMP_IMPID_NOT_SPECIFIED);
}

/*
 * True if the range of an MD in @tops overlaps the range of a lower MD, that
 * is, it is not empty and begins below the top of some lower MD
 */
static bool tops_overlap(const uint32_t *tops, uint32_t n)
{
    uint32_t highest = 0;

    for (uint32_t m = 1; m < n; m++) {
        if (tops[m - 1] > highest)
            highest = tops[m - 1];
        if ((tops[m] > tops[m - 1]) && (tops[m - 1] < highest))
            return true;
    }

    return false;
}

/*
 * The MD that entry @j belongs to in @tops, that is, the lowest MD m with
 * j < tops[m], or -1 if none
 */
static int entry_owner(const uint32_t *tops, uint32_t n, uint32_t j)
{
    for (uint32_t m = 0; m < n; m++) {
        if (j < tops[m])
            return (int)m;
    }

    return -1;
}

/*
 * True if the recorded MDCFG writes are exactly the (MD, top) pairs in
 * @expect
 */
static bool mdcfg_log_is(const uint32_t expect[][2], uint32_t n)
{
    if (mdcfg_log_len != n)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        if ((mdcfg_log_md[i] != expect[i][0]) ||
            (mdcfg_log_top[i] != expect[i][1]))
            return false;
    }

    return true;
}

/* The exhaustive MDCFG update test covers MD(0) ~ MD(3) with tops 0 ~ 5 */
#define UPDATE_MD_NUM       4
#define UPDATE_TOP_MAX      5

/* The number of codes of @n digits, each 0 ~ UPDATE_TOP_MAX */
static uint32_t update_codes(uint32_t n)
{
    uint32_t codes = 1;

    for (uint32_t i = 0; i < n; i++)
        codes *= UPDATE_TOP_MAX + 1;

    return codes;
}

/* Split @code into @n digits 0 ~ UPDATE_TOP_MAX, and return their sum */
static uint32_t update_digits(uint32_t code, uint32_t *digits, uint32_t n)
{
    uint32_t sum = 0;

    for (uint32_t i = 0; i < n; i++) {
        digits[i] = code % (UPDATE_TOP_MAX + 1);
        code /= UPDATE_TOP_MAX + 1;
        sum += digits[i];
    }

    return sum;
}

/*
 * True if every entry that moves to another MD from the MDCFG table @before to
 * the MDCFG table @after leaves and joins only MDs in @mds
 */
static bool owner_changes_within(const uint32_t *before, const uint32_t *after,
                                 uint64_t mds)
{
    /* A top reaches UPDATE_TOP_MAX plus counts of up to UPDATE_TOP_MAX */
    for (uint32_t j = 0; j < 2 * UPDATE_TOP_MAX; j++) {
        int from = entry_owner(before, UPDATE_MD_NUM, j);
        int to = entry_owner(after, UPDATE_MD_NUM, j);

        if (from == to)
            continue;
        if ((from >= 0 && !((mds >> from) & 1)) || (to >= 0 && !((mds >> to) & 1)))
            return false;
    }

    return true;
}

/*
 * Program the MDCFG table @cur, give MD(@start) ~ MD(@start + @k - 1) @counts
 * entries, and check every MDCFG write of the update and the affected MDs
 * reported for it
 */
static int check_mdcfg_update(IOPMP_t *iopmp, const uint32_t *cur,
                              uint32_t start, const uint32_t *counts,
                              uint32_t k)
{
    uint32_t next[UPDATE_MD_NUM], tops[UPDATE_MD_NUM];
    uint32_t num_entries[UPDATE_MD_NUM];
    uint32_t top, written = 0;
    bool cur_overlap = tops_overlap(cur, UPDATE_MD_NUM);
    enum iopmp_error ret, ret_aff;
    uint64_t affected;

    memcpy(next, cur, sizeof(next));
    top = (start != 0) ? cur[start - 1] : 0;
    for (uint32_t i = 0; i < k; i++) {
        top += counts[i];
        next[start + i] = top;
    }

    FAIL_IF(libiopmp_setup_preinit_mdcfg(iopmp, cur, UPDATE_MD_NUM) != IOPMP_OK);
    ret_aff = iopmp_get_md_entry_association_affected_mds(iopmp, start, counts,
                                                          k, &affected);
    memcpy(num_entries, counts, k * sizeof(num_entries[0]));
    mdcfg_log_start();
    ret = iopmp_set_md_entry_association_multi(iopmp, start, num_entries, k);
    mdcfg_log_on = false;

    /* An update to an overlapping table is refused before any write */
    if (tops_overlap(next, UPDATE_MD_NUM)) {
        FAIL_IF(ret != IOPMP_ERR_NOT_ALLOWED);
        FAIL_IF(ret_aff != IOPMP_ERR_NOT_ALLOWED);
        FAIL_IF(mdcfg_log_len != 0);
        return 0;
    }
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(ret_aff != IOPMP_OK);
    for (uint32_t i = 0; i < k; i++)
        FAIL_IF(num_entries[i] != counts[i]);

    /* With an overlap already, any MD can be affected */
    FAIL_IF(cur_overlap && (affected != ((uint64_t)1 << CFG_MD_NUM) - 1));

    /*
     * Each MD is written at most once, no write makes the table overlap, and
     * only the reported MDs gain or lose entries
     */
    memcpy(tops, cur, sizeof(tops));
    for (uint32_t i = 0; i < mdcfg_log_len; i++) {
        uint32_t m = mdcfg_log_md[i];
        uint32_t before[UPDATE_MD_NUM];

        FAIL_IF(m >= UPDATE_MD_NUM || ((written >> m) & 1));
        written |= 1U << m;
        memcpy(before, tops, sizeof(before));
        tops[m] = mdcfg_log_top[i];
        FAIL_IF(!cur_overlap && tops_overlap(tops, UPDATE_MD_NUM));
        FAIL_IF(!owner_changes_within(before, tops, affected));
    }

    /* The update ends at @next, and writes exactly the MDs that change */
    for (uint32_t m = 0; m < UPDATE_MD_NUM; m++) {
        FAIL_IF(tops[m] != next[m]);
        FAIL_IF(read_register(&iopmp_dev, MDCFG_TABLE_BASE_OFFSET + (m * 4), 4) != next[m]);
        FAIL_IF(((written >> m) & 1) != (cur[m] != next[m]));
    }

    return 0;
}

int main(void)
{
    IOPMP_t iopmp = {0};
    enum iopmp_error ret;
    uint32_t num_encoded;
    uint32_t val_u32;
    uint64_t val_u64;
    struct iopmp_entry entries[8] = {0};

    FAIL_IF(create_memory(1) < 0)

    // Configure and reset IOPMP device
    cfg.vendor = 1;
    cfg.specver = 1;
    cfg.impid = 0;
    cfg.no_err_rec = false;
    cfg.md_num = CFG_MD_NUM;
    cfg.addrh_en = true;
    cfg.tor_en = true;
    cfg.rrid_num = CFG_RRID_NUM;
    cfg.entry_num = CFG_ENTRY_NUM;
    cfg.prio_entry = 16;
    cfg.prio_ent_prog = false;
    cfg.non_prio_en = true;
    cfg.msi_en = true;
    cfg.peis = true;
    cfg.pees = true;
    cfg.sps_en= true;
    cfg.stall_en = true;
    cfg.mfr_en = true;
    cfg.mdcfg_fmt = 0;
    cfg.srcmd_fmt = 0;
    cfg.md_entry_num = 0;
    cfg.xinr = false;
    cfg.no_x = false;
    cfg.no_w = false;
    cfg.rrid_transl_en = true;
    cfg.rrid_transl_prog = false;
    cfg.rrid_transl = 48;
    cfg.entryoffset = 0x2000;
    cfg.granularity = MIN_GRANULARITY;
    cfg.imp_mdlck = true;
    cfg.imp_err_reqid_eid = true;
    cfg.imp_rridscp = true;
    cfg.imp_stall_buffer = true;
    cfg.stall_buffer_size = 32;

    /* Start unit tests */

#if (SRC_ENFORCEMENT_EN == 0)
    bool val_bool, val_bool_2;
    IOPMP_ERR_REPORT_t err_report = {0};
    IOPMP_SRCMD_PERM_CFG_t perm_cfg;
    struct iopmp_entry rb_entries[8] = {0};
    uint64_t val_u64_2, val_u64_3;
    uint32_t val_u32_2;
    uint16_t val_u16;

    START_TEST("Test OFF - Read Access permissions");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_FORCE_OFF | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single OFF entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_OFF | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 0, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test OFF - Write Access permissions");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_FORCE_OFF | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single OFF entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_OFF | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 0, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test OFF - Instruction Fetch permissions");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_FORCE_OFF | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single OFF entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_OFF | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 0, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test OFF - UNKNOWN RRID ERROR");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_FORCE_OFF | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single OFF entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_OFF | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(70, 364, 0, 0, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, UNKNOWN_RRID);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en,
                  "Test TOR - Partial hit on a priority rule error",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_R);
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 3, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, PARTIAL_HIT_ON_PRIORITY);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en, "Test TOR - 4Byte Read Access",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_R);
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en && iopmp_dev.reg_file.hwcfg2.sps_en,
                  "Test TOR - 4Byte Read Access with SRCMD_R not set",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_R);
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_READ_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en && !iopmp_dev.reg_file.hwcfg2.sps_en,
                  "Test TOR - 4Byte Read Access, SRCMD_R not set, SPS disabled",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_R);
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en, "Test TOR - 4Byte AMO Write Access",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en,
                  "Test TOR - 4Byte Non-AMO Write Access",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_W, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_W));
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_W));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, WRITE_ACCESS, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg0.tor_en, "Test TOR - 4Byte Write Access",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0, 368,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_W, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);  // Two TOR entries
    FAIL_IF(entries[0].addr != 0);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_W));
    FAIL_IF(entries[1].addr != (368 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_W));
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 2, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_WRITE_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test NA4 - 4Byte Read Access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NA4 - 4Byte No Read Access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NA4);
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_READ_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.sps_en,
                  "Test NA4 - 4Byte No SPS Read Access error",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x0, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x0);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_READ_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test NA4 - 4Byte Write Access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NA4 - 4Byte Non-AMO Write Access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_W, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_W));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, WRITE_ACCESS, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NA4 - 4Byte No Write Access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_WRITE_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.sps_en,
                  "Test NA4 - 4Byte No SPS Write Access error",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x0, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x0);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_WRITE_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test NA4 - 4Byte Execute Access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_X | IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_X | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NA4 - 4Byte No Execute Access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.sps_en,
                  "Test NA4 - 4Byte No SPS.X, Execute Access",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x0, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x0);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4,
                             IOPMP_ENTRY_X | IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_X | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 2, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test NA4 - 8Byte Access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 364, 0, 3, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, PARTIAL_HIT_ON_PRIORITY);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NA4 - For exact 4 Byte error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 364, 4, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NA4 entry
    FAIL_IF(entries[0].addr != (364 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NA4 | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 368, 0, 0, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte read access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte read access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NAPOT);
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, READ_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_READ_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte write access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NAPOT);
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_WRITE_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte write access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte Non-AMO write access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_W, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_W));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, WRITE_ACCESS, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte Instruction access error");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NAPOT);
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test NAPOT - 8 Byte Instruction access");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.non_prio_en,
                  "Test NAPOT - 8 Byte Instruction access for non-priority Entry",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 31, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 31, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 17;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 17);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 296, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (296 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x10, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x10);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 32, 0x10, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x10);
    val_u32 = 25;
    ret = iopmp_set_md_entry_association(&iopmp, 4, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 25);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NAPOT);
    ret = iopmp_set_entry(&iopmp, entries, 18);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 20);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test NAPOT - 8 Byte Instruction access when xinr=1");
    cfg.xinr = true;
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, 0, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != IOPMP_ENTRY_A_NAPOT);
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    iopmp_trans_req.perm = READ_ACCESS; // Since xinr=1, we expect ttype="Read access" in CHECK_IOPMP_TRANS()
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_READ_ACCESS);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    cfg.xinr = false;
    END_TEST();

    START_TEST_IF(iopmp_dev.imp_mdlck, "Test MDLCK, updating locked srcmd_en field",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x8;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.imp_mdlck, "Test MDLCK, updating unlocked srcmd_en field",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x4;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x4);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test MDCFG_LCK, updating locked MDCFG field");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 4;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test MDCFG_LCK, updating unlocked MDCFG field");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 2;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test Entry_LCK, updating locked ENTRY field");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 4;
    ret = iopmp_lock_entries(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test Entry_LCK, updating unlocked ENTRY field");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 4;
    ret = iopmp_lock_entries(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 5;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 5);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 4);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test SRCMD_EN lock bit, updating locked SRCMD Table");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0, 0, &val_u64, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test SRCMD_EN lock bit, updating unlocked SRCMD Table");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 1, 0, 0, &val_u64, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 5;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 5);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 4);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.imp_mdlck, "Test MDLCK register lock bit",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x4;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);   // MD[2] is locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x4);
    ret = iopmp_lock_md(&iopmp, &val_u64, true);    // Locking MDLCK register
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x8;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);   // Trying to lock MD[3] but it shouldn't be locked
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test MDCFG_LCK register lock bit");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 4;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, false);    // MD[0]-MD[3] are locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, true);     // MDCFGLCK is locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    val_u32 = 8;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, false);    // Updating locked MD's MD[0]-MD[1] are locked
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST("Test Entry_LCK register lock bit");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u32 = 4;
    ret = iopmp_lock_entries(&iopmp, &val_u32, false);  // ENTRY[0]-ENTRY[3] are locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    ret = iopmp_lock_entries(&iopmp, &val_u32, true);   // ENTRYLCK is locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    val_u32 = 8;
    ret = iopmp_lock_entries(&iopmp, &val_u32, false);  // Updating locked entries but ENTRYLCK was locked
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.mfr_en, "Test MFR Extension",
    // Following the previous test
    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    uint16_t svi = 0;
    uint16_t svw = 0;
    ret = iopmp_mfr_get_sv_window(&iopmp, &svi, &svw);
    FAIL_IF(ret != IOPMP_ERR_NOT_EXIST);
    FAIL_IF(svi != 0);
    FAIL_IF(svw != 0);
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    ret = iopmp_mfr_get_sv_window(&iopmp, &svi, &svw);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(svi != 0);
    FAIL_IF(svw != 4);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.imp_mdlck, "Test MDLCK, updating locked srcmd_enh field",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x80000000;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);   // MD[31] is locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, NOT_HIT_ANY_RULE);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.imp_mdlck, "Test MDLCK, updating unlocked srcmd_enh field",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_u64 = 0x100000000;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);   // MD[32] is locked
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x100000000);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.peis, "Test Interrupt Suppression is Enabled",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_SIXE | IOPMP_ENTRY_R, 0, &num_encoded);  // Address Mode is NAPOT, with read permission and ixe suppression
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_SIXE | IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((intrpt == 1)); // Interrupt is suppressed
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test Interrupt Suppression is disabled");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((intrpt == 0)); // Interrupt is not suppressed
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.pees, "Test Error Suppression is Enabled",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = true;
    ret = iopmp_set_global_err_resp(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_SEXE | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_SEXE | IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));    // Address Mode is NAPOT, with read permission and exe suppression
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.status != IOPMP_SUCCESS));
    FAIL_IF((iopmp_trans_rsp.rrid != 2));
    FAIL_IF((iopmp_trans_rsp.user != USER));
    error_record_chk(&iopmp_dev, NO_ERROR, INSTR_FETCH, 360, 0);
    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_ERR_NOT_EXIST);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.pees,
                  "Test Error Suppression is Enabled but rs is zero",
    // Receiver Port Signals
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_SEXE | IOPMP_ENTRY_R, 0, &num_encoded);  // Address Mode is NAPOT, with read permission and exe suppression
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_SEXE | IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.status != IOPMP_SUCCESS));
    FAIL_IF((iopmp_trans_rsp.rrid != 2));
    FAIL_IF((iopmp_trans_rsp.user != USER));
    error_record_chk(&iopmp_dev, NO_ERROR, INSTR_FETCH, 360, 0);
    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_ERR_NOT_EXIST);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test Error Suppression is disabled");
    // Receiver Port Signals
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.status != IOPMP_ERROR));
    FAIL_IF((iopmp_trans_rsp.rrid != 2));
    FAIL_IF((iopmp_trans_rsp.user != 0));
    error_record_chk(&iopmp_dev, ILLEGAL_INSTR_FETCH, INSTR_FETCH, 360, 1);
    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF((err_report.etype != IOPMP_ETYPE_INST_FETCH));
    FAIL_IF((err_report.ttype != IOPMP_TTYPE_INST_FETCH));
    FAIL_IF((err_report.addr != (360 >> 2)));
    FAIL_IF((err_report.rrid != 2));
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.peis && iopmp_dev.reg_file.hwcfg2.pees,
                  "Test Interrupt and Error Suppression is Enabled",
    // Receiver Port Signals
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = true;
    ret = iopmp_set_global_err_resp(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_SEXE | IOPMP_ENTRY_SIXE | IOPMP_ENTRY_R, 0, &num_encoded);  // Address Mode is NAPOT, with read permission and ixe/exe suppression
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_SEXE | IOPMP_ENTRY_SIXE | IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((intrpt == 1));
    FAIL_IF((iopmp_trans_rsp.status != IOPMP_SUCCESS));
    FAIL_IF((iopmp_trans_rsp.rrid != 2));
    FAIL_IF((iopmp_trans_rsp.user != USER));
    error_record_chk(&iopmp_dev, ILLEGAL_INSTR_FETCH, INSTR_FETCH, 360, 0);
    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_ERR_NOT_EXIST);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST("Test Interrupt and Error Suppression is disabled");
    // Receiver Port Signals
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((intrpt != 1));
    FAIL_IF((iopmp_trans_rsp.status != IOPMP_ERROR));
    FAIL_IF((iopmp_trans_rsp.rrid != 2));
    error_record_chk(&iopmp_dev, ILLEGAL_INSTR_FETCH, INSTR_FETCH, 360, 1);
    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF((err_report.etype != IOPMP_ETYPE_INST_FETCH));
    FAIL_IF((err_report.ttype != IOPMP_TTYPE_INST_FETCH));
    FAIL_IF((err_report.addr != (360 >> 2)));
    FAIL_IF((err_report.rrid != 2));
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.stall_en && iopmp_dev.imp_rridscp, "Stall MD Feature",
    cfg.imp_stall_buffer = true;
    cfg.stall_buffer_size = 32;
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 5, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 5, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);
    val_u64 = 0x8;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true);
    FAIL_IF(ret != IOPMP_OK);
    uint32_t stat = 0U;
    val_u32 = 5;
    ret = iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);

    receiver_port(5, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.rrid_stalled != 1));
    val_u32 = 5;
    ret = iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);
    FAIL_IF((iopmp_trans_rsp.rrid != 5));
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.stall_en && iopmp_dev.imp_rridscp,
                  "Faulting Stalled Transactions Feature",
    cfg.imp_stall_buffer = false;
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = true;
    ret = iopmp_set_stall_violation_en(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    ret = iopmp_set_rrid_md_association(&iopmp, 5, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 5, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_X, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_X));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);
    val_u64 = 0x8;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true);
    FAIL_IF(ret != IOPMP_OK);
    uint32_t stat = 0U;
    val_u32 = 5;
    ret = iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);

    receiver_port(5, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.rrid_stalled == 1));
    val_u32 = 5;
    ret = iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);
    FAIL_IF((iopmp_trans_rsp.rrid != 5));
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, STALLED_TRANSACTION);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    // Reset configuration
    cfg.imp_stall_buffer = true;
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg3.rrid_transl_en, "Test Cascading IOPMP Feature",
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 32, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 32, 0x8, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 3, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF((iopmp_trans_rsp.rrid_transl != iopmp_dev.reg_file.hwcfg3.rrid_transl));
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.msi_en,
                  "ERR_MSIADDR alone carries an MSI address above 4G",
    uint64_t msiaddr64;
    uint16_t msidata;
    /* Without ERR_MSIADDRH, ERR_MSIADDR alone carries bits 33:2 */
    cfg.addrh_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    msiaddr64 = 0x100000000ULL;
    msidata = 0x8F;
    FAIL_IF(iopmp_set_msi_info(&iopmp, &msiaddr64, &msidata) != IOPMP_OK);
    FAIL_IF(msiaddr64 != 0x100000000ULL);
    cfg.addrh_en = true;
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.msi_en,
                  "Init keeps bits 33:32 of the ERR_MSIADDR address",
    uint64_t msiaddr64;
    uint16_t msidata;
    cfg.addrh_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* Earlier software left the MSI address 0x1_0000_0000 */
    write_register(&iopmp_dev, ERR_MSIADDR_OFFSET, 0x40000000, 4);
    FAIL_IF(iopmp_init(&iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_get_msi_addr(&iopmp, &msiaddr64) != IOPMP_OK);
    FAIL_IF(msiaddr64 != 0x100000000ULL);
    /* A stale cache of 0 would skip this write */
    msiaddr64 = 0;
    FAIL_IF(iopmp_get_msi_data(&iopmp, &msidata) != IOPMP_OK);
    FAIL_IF(iopmp_set_msi_info(&iopmp, &msiaddr64, &msidata) != IOPMP_OK);
    FAIL_IF(read_register(&iopmp_dev, ERR_MSIADDR_OFFSET, 4) != 0);
    cfg.addrh_en = true;
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.msi_en, "Test MSI Write error",
    uint64_t read_data;
    uint64_t msiaddr64;
    uint16_t msidata;
    reset_iopmp(&iopmp_dev, &cfg);
    bus_error = 0x8000;

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = true;
    ret = iopmp_set_msi_sel(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    msiaddr64 = 0x8000;
    msidata = 0x8F;
    ret = iopmp_set_msi_info(&iopmp, &msiaddr64, &msidata);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(msiaddr64 != 0x8000);
    FAIL_IF(msidata != 0x8F);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    bus_error = 0;
    read_memory(0x8000, 4, &read_data);
    FAIL_IF(intrpt == 1);
    FAIL_IF(read_data == 0x8F); // Interrupt is not suppressed
    val_bool = false;
    FAIL_IF(iopmp_get_and_clear_msi_werr(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_get_and_clear_msi_werr(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != false);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)

    START_TEST_IF(iopmp_dev.reg_file.hwcfg2.msi_en, "Test MSI",
    uint64_t read_data;
    uint64_t msiaddr64;
    uint16_t msidata;
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_global_intr(&iopmp, true);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = true;
    ret = iopmp_set_msi_sel(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    msiaddr64 = 0x8000;
    msidata = 0x8F;
    ret = iopmp_set_msi_info(&iopmp, &msiaddr64, &msidata);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(msiaddr64 != 0x8000);
    FAIL_IF(msidata != 0x8F);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x80000000, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    ret = iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x80000000, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x80000000);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 31, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 1);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(2, 360, 0, 3, INSTR_FETCH, 0, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    read_memory(0x8000, 4, &read_data);
    FAIL_IF(intrpt == 1);
    FAIL_IF(read_data != 0x8F); // Interrupt is not suppressed
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_ERROR, ILLEGAL_INSTR_FETCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();)


    /**********************************************************************/
    /* Instance getters that report the reset state                       */
    /**********************************************************************/
    START_TEST("Check no_x is reported only when xinr is 0");
    cfg.no_x = true;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_no_x(&iopmp) != true);
    /* no_x has no effect when xinr is 1 */
    cfg.xinr = true;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_no_x(&iopmp) != false);
    cfg.xinr = false;
    cfg.no_x = false;
    END_TEST();

    START_TEST("Get granularity detected at initialization");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != iopmp_dev.granularity);
    END_TEST();

    START_TEST("Get the number of locked entries after reset");
    FAIL_IF(iopmp_get_locked_entry_num(&iopmp) != 0);
    FAIL_IF(iopmp_is_entrylck_locked(&iopmp) != false);
    END_TEST();

    START_TEST("Check stall-related features are detected");
    FAIL_IF(iopmp_get_support_stall(&iopmp) != iopmp_dev.reg_file.hwcfg2.stall_en);
    FAIL_IF(iopmp_get_support_stall_by_rrid(&iopmp) != iopmp_dev.imp_rridscp);
    END_TEST();

    START_TEST("Get ERR_CFG related states after reset");
    FAIL_IF(iopmp_is_err_cfg_locked(&iopmp) != false);
    FAIL_IF(iopmp_get_global_intr(&iopmp) != false);
    FAIL_IF(iopmp_get_global_err_resp(&iopmp) != false);
    FAIL_IF(iopmp_get_msi_sel(&iopmp) != false);
    FAIL_IF(iopmp_get_stall_violation_en(&iopmp) != false);
    END_TEST();

    START_TEST("Get MDLCK state after reset");
    FAIL_IF(iopmp_is_mdlck_locked(&iopmp) != false);
    ret = iopmp_get_locked_md(&iopmp, &val_u64, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0);
    FAIL_IF(val_bool != false);
    END_TEST();

    START_TEST("Get MDLCK state with invalid arguments");
    FAIL_IF(iopmp_get_locked_md(&iopmp, NULL, &val_bool) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_locked_md(&iopmp, &val_u64, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Get MDCFGLCK state after reset");
    ret = iopmp_is_mdcfglck_locked(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    ret = iopmp_get_locked_mdcfg_num(&iopmp, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 0);
    END_TEST();

    START_TEST("Get MDCFGLCK state with invalid arguments");
    FAIL_IF(iopmp_is_mdcfglck_locked(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_locked_mdcfg_num(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    /**********************************************************************/
    /* SRCMD table (format 0) queries and locking                         */
    /**********************************************************************/
    START_TEST("Get RRID/MD association of an untouched RRID");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_get_rrid_md_association(&iopmp, 2, &val_u64, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0);
    FAIL_IF(val_bool != false);
    END_TEST();

    START_TEST("Get RRID/MD association reflects a previous write");
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x18, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x18);
    ret = iopmp_get_rrid_md_association(&iopmp, 2, &val_u64, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x18);
    FAIL_IF(val_bool != false);
    END_TEST();

    START_TEST("Clear MDs from a RRID/MD association");
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0, 0x10, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    END_TEST();

    START_TEST("Get RRID/MD association with invalid arguments");
    FAIL_IF(iopmp_get_rrid_md_association(&iopmp, CFG_RRID_NUM, &val_u64, &val_bool) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_rrid_md_association(&iopmp, 2, NULL, &val_bool) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_rrid_md_association(&iopmp, 2, &val_u64, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Set RRID/MD association with invalid arguments");
    FAIL_IF(iopmp_set_rrid_md_association(&iopmp, CFG_RRID_NUM, 0x1, 0, &val_u64, false) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_rrid_md_association(&iopmp, 2, 0x1, 0, NULL, false) != IOPMP_ERR_INVALID_PARAMETER);
    /* MD(63) does not exist because HWCFG0.md_num is 63 */
    FAIL_IF(iopmp_set_rrid_md_association(&iopmp, 2, (uint64_t)1 << CFG_MD_NUM, 0, &val_u64, false) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_rrid_md_association(&iopmp, 2, 0, (uint64_t)1 << CFG_MD_NUM, &val_u64, false) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Check SRCMD_EN(rrid) lock state and lock it");
    ret = iopmp_is_srcmd_table_fmt_0_locked(&iopmp, 2, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    ret = iopmp_lock_srcmd_table_fmt_0(&iopmp, 2);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_is_srcmd_table_fmt_0_locked(&iopmp, 2, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    END_TEST();

    START_TEST("Set RRID/MD association of a locked SRCMD_EN(rrid)");
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x1, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Lock/query SRCMD table with invalid arguments");
    FAIL_IF(iopmp_lock_srcmd_table_fmt_0(&iopmp, CFG_RRID_NUM) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_is_srcmd_table_fmt_0_locked(&iopmp, CFG_RRID_NUM, &val_bool) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_is_srcmd_table_fmt_0_locked(&iopmp, 2, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Set RRID/MD association of a MD locked by MDLCK");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = 0x4;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x4);
    FAIL_IF(iopmp_is_mdlck_locked(&iopmp) != false);
    ret = iopmp_get_locked_md(&iopmp, &val_u64, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x4);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x4, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Lock MDLCK register and reject a later change");
    val_u64 = 0x4;
    ret = iopmp_lock_md(&iopmp, &val_u64, true);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_is_mdlck_locked(&iopmp) != true);
    /* Requesting exactly what is already locked is accepted */
    val_u64 = 0x4;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, true) != IOPMP_OK);
    /* Requesting anything more is rejected */
    val_u64 = 0x8;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, true) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Lock MD with invalid arguments");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_lock_md(&iopmp, NULL, false) != IOPMP_ERR_INVALID_PARAMETER);
    /* Locking nothing is a no-op that succeeds */
    val_u64 = 0;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, false) != IOPMP_OK);
    /* MD(63) does not exist */
    val_u64 = (uint64_t)1 << CFG_MD_NUM;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, false) != IOPMP_ERR_NOT_SUPPORTED);
    END_TEST();

    START_TEST("Lock a low MD after a high MD keeps the high MD locked");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = (uint64_t)1 << 35;
    ret = iopmp_lock_md(&iopmp, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    /* No MD above 30 is requested, so MDLCKH is not written */
    val_u64 = 0x4;
    ret = iopmp_lock_md(&iopmp, &val_u64, true);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != (((uint64_t)1 << 35) | 0x4));
    ret = iopmp_get_locked_md(&iopmp, &val_u64, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != (((uint64_t)1 << 35) | 0x4));
    FAIL_IF(val_bool != true);
    /* MD 35 is still locked, so asking for it again is a no-op */
    val_u64 = (uint64_t)1 << 35;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, true) != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, (uint64_t)1 << 35, 0,
                                        &val_u64, false);
    FAIL_IF(ret != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    /**********************************************************************/
    /* MDCFG table (format 0)                                             */
    /**********************************************************************/
    START_TEST("Program the whole MDCFG table");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    END_TEST();

    START_TEST("Get MD/entry association of every MD");
    for (uint32_t m = 0; m < CFG_MD_NUM; m++) {
        ret = iopmp_get_md_entry_association(&iopmp, m, &val_u32, &val_u32_2);
        FAIL_IF(ret != IOPMP_OK);
        FAIL_IF(val_u32 != m * ENTRY_PER_MD);
        FAIL_IF(val_u32_2 != ENTRY_PER_MD);
    }
    END_TEST();

    START_TEST("Get MD/entry association with invalid arguments");
    FAIL_IF(iopmp_get_md_entry_association(&iopmp, CFG_MD_NUM, &val_u32, &val_u32_2) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_md_entry_association(&iopmp, 0, NULL, &val_u32_2) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_md_entry_association(&iopmp, 0, &val_u32, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Set MD/entry association with invalid arguments");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u32 = 4;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, CFG_MD_NUM, &val_u32, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, &val_u32, CFG_MD_NUM + 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, NULL, 1) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Set MD/entry association beyond the number of entries");
    val_u32 = CFG_ENTRY_NUM + 1;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, &val_u32, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Set MD/entry association of zero MD is a no-op");
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, &val_u32, 0) != IOPMP_OK);
    END_TEST();

    START_TEST("Set MD/entry association checks every MD before writing any");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    {
        /* MD(1) is out of bounds, so MD(0) is not written either */
        uint32_t num_entries[2] = {ENTRY_PER_MD / 2, CFG_ENTRY_NUM};
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
        /* A count that wraps the top around is out of bounds as well */
        num_entries[1] = UINT32_MAX;
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    }
    for (uint32_t m = 0; m < 2; m++) {
        ret = iopmp_get_md_entry_association(&iopmp, m, &val_u32, &val_u32_2);
        FAIL_IF(ret != IOPMP_OK);
        FAIL_IF(val_u32 != m * ENTRY_PER_MD);
        FAIL_IF(val_u32_2 != ENTRY_PER_MD);
    }
    END_TEST();

    START_TEST("Set MD/entry association refuses overlapping MD ranges");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    /*
     * MDCFG(0).t = 20 empties MD(1) and puts entries 16 ~ 19 in the ranges of
     * MD(0) and MD(2)
     */
    val_u32 = 20;
    FAIL_IF(iopmp_set_md_entry_association(&iopmp, 0, &val_u32) != IOPMP_ERR_NOT_ALLOWED);
    ret = iopmp_get_md_entry_association(&iopmp, 0, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32_2 != ENTRY_PER_MD);
    /* Giving MD(1) no entry at the same time keeps the ranges apart */
    {
        uint32_t num_entries[2] = {20, 0};
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 2) != IOPMP_OK);
    }
    ret = iopmp_get_md_entry_association(&iopmp, 2, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32 != 20 || val_u32_2 != 4);
    /*
     * An overlap between MD(3) and MD(1) refuses an update of other MDs, and
     * only an update covering MD(3) fixes it
     */
    {
        uint32_t tops[4] = {8, 16, 4, 24};
        uint32_t num_entries[2] = {ENTRY_PER_MD, ENTRY_PER_MD};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 4) != IOPMP_OK);
        val_u32 = 0;
        FAIL_IF(iopmp_set_md_entry_association(&iopmp, 10, &val_u32) != IOPMP_ERR_NOT_ALLOWED);
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 2, num_entries, 2) != IOPMP_OK);
    }
    ret = iopmp_get_md_entry_association(&iopmp, 3, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32 != 24 || val_u32_2 != ENTRY_PER_MD);
    END_TEST();

    START_TEST("An MD starts at the highest top of the lower MDs");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        uint32_t tops[3] = {30, 10, 40};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 3) != IOPMP_OK);
    }
    /* Entry 10 ~ 29 belong to MD(0), so MD(2) owns entry 30 ~ 39 only */
    ret = iopmp_get_md_entry_association(&iopmp, 1, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32 != 30 || val_u32_2 != 0);
    ret = iopmp_get_md_entry_association(&iopmp, 2, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32 != 30 || val_u32_2 != 10);
    END_TEST();

    START_TEST("Set MD/entry association orders the MDCFG writes");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        /*
         * Increases go from the top down: writing MDCFG(1).t = 40 first would
         * leave MDCFG(2).t = 30 below it
         */
        uint32_t tops[4] = {10, 20, 30, 45};
        uint32_t num_entries[4] = {10, 30, 2, 3};
        const uint32_t expect[][2] = {{2, 42}, {1, 40}};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 4) != IOPMP_OK);
        mdcfg_log_start();
        ret = iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 4);
        mdcfg_log_on = false;
        FAIL_IF(ret != IOPMP_OK || !mdcfg_log_is(expect, 2));
    }
    {
        /* Decreases go from the bottom up, and MDCFG(3).t stays unwritten */
        uint32_t num_entries[4] = {5, 5, 10, 25};
        const uint32_t expect[][2] = {{0, 5}, {1, 10}, {2, 20}};
        mdcfg_log_start();
        ret = iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 4);
        mdcfg_log_on = false;
        FAIL_IF(ret != IOPMP_OK || !mdcfg_log_is(expect, 3));
    }
    {
        /*
         * MD(3) and MD(4) of {30, 40, 50, 0, 0} take their lower bounds from
         * the MD before them, so they go up from the bottom
         */
        uint32_t tops[5] = {30, 40, 50, 0, 0};
        uint32_t num_entries[2] = {10, 10};
        const uint32_t expect[][2] = {{3, 60}, {4, 70}};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 5) != IOPMP_OK);
        mdcfg_log_start();
        ret = iopmp_set_md_entry_association_multi(&iopmp, 3, num_entries, 2);
        mdcfg_log_on = false;
        FAIL_IF(ret != IOPMP_OK || !mdcfg_log_is(expect, 2));
    }
    {
        /*
         * MDCFG(3).t goes up only after MDCFG(1).t has gone down, or MD(3)
         * would overlap MD(1) on entries 0 ~ 9
         */
        uint32_t tops[5] = {0, 10, 0, 0, 0};
        uint32_t num_entries[4] = {0, 0, 0, 10};
        const uint32_t expect[][2] = {{1, 0}, {3, 10}};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 5) != IOPMP_OK);
        mdcfg_log_start();
        ret = iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries, 4);
        mdcfg_log_on = false;
        FAIL_IF(ret != IOPMP_OK || !mdcfg_log_is(expect, 2));
    }
    END_TEST();

    START_TEST("MDCFG updates never pass through overlapping ranges");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /*
     * Every MDCFG table, and every update that keeps the tops within
     * UPDATE_TOP_MAX. The MDs after MD(UPDATE_MD_NUM - 1) stay 0
     */
    for (uint32_t t = 0; t < update_codes(UPDATE_MD_NUM); t++) {
        uint32_t cur[UPDATE_MD_NUM], counts[UPDATE_MD_NUM];

        update_digits(t, cur, UPDATE_MD_NUM);
        for (uint32_t start = 0; start < UPDATE_MD_NUM; start++) {
            for (uint32_t k = 1; start + k <= UPDATE_MD_NUM; k++) {
                for (uint32_t c = 0; c < update_codes(k); c++) {
                    if (update_digits(c, counts, k) > UPDATE_TOP_MAX)
                        continue;
                    /* check_mdcfg_update() reports the failure itself */
                    if (check_mdcfg_update(&iopmp, cur, start, counts, k) != 0)
                        return -1;
                }
            }
        }
    }
    END_TEST();

    START_TEST("Report the MDs that an MD/entry association update affects");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        /*
         * {10, 20, 30, 45} to {10, 40, 42, 45} moves entries among MD(1) ~
         * MD(3)
         */
        uint32_t tops[4] = {10, 20, 30, 45};
        uint32_t num_entries[4] = {10, 30, 2, 3};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 4) != IOPMP_OK);
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 0, num_entries, 4, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != 0xE);
        /* Nothing is written */
        FAIL_IF(read_register(&iopmp_dev, MDCFG_TABLE_BASE_OFFSET + 4, 4) != 20);
        /* No MD for no update */
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 0, num_entries, 0, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != 0);
    }
    {
        /*
         * Bringing MD(3) of {30, 40, 50, 0, 0} into use changes MD(3) and the
         * lower bound of MD(4)
         */
        uint32_t tops[5] = {30, 40, 50, 0, 0};
        val_u32 = 10;
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 5) != IOPMP_OK);
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 3, &val_u32, 1, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != 0x18);
        /* Giving MD(3) no entry writes MDCFG(3).t = 50 but changes no MD */
        val_u32 = 0;
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 3, &val_u32, 1, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != 0);
    }
    {
        /* With MD(3) overlapping MD(1), any MD can be affected */
        uint32_t tops[4] = {8, 16, 4, 24};
        uint32_t num_entries[2] = {8, 8};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 4) != IOPMP_OK);
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 2, num_entries, 2, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != ((uint64_t)1 << CFG_MD_NUM) - 1);
        /* An update that keeps the overlap is refused */
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 0, num_entries, 1, &val_u64) != IOPMP_ERR_NOT_ALLOWED);
    }
    FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 0, &val_u32, 1, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 0, NULL, 1, &val_u64) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, CFG_MD_NUM, &val_u32, 1, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Set MD/entry association above an overlap that MDCFGLCK locks");
    {
        /* MD(2) overlaps MD(0), and MDCFG(3).t is below MDCFG(2).t */
        uint32_t tops[4] = {30, 10, 40, 0};
        uint32_t num_entries[2] = {10, 5};

        FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 4) != IOPMP_OK);
        val_u32 = 4;
        FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, false) != IOPMP_OK);
        FAIL_IF(iopmp_get_md_entry_association_affected_mds(&iopmp, 4, num_entries, 2, &val_u64) != IOPMP_OK);
        FAIL_IF(val_u64 != 0x70);
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 4, num_entries, 2) != IOPMP_OK);
        FAIL_IF(read_register(&iopmp_dev, MDCFG_TABLE_BASE_OFFSET + (4 * 4), 4) != 50);
        ret = iopmp_get_md_entry_association(&iopmp, 4, &val_u32, &val_u32_2);
        FAIL_IF(ret != IOPMP_OK || val_u32 != 40 || val_u32_2 != 10);
        ret = iopmp_get_md_entry_association(&iopmp, 5, &val_u32, &val_u32_2);
        FAIL_IF(ret != IOPMP_OK || val_u32 != 50 || val_u32_2 != 5);
    }
    END_TEST();

    START_TEST("Lock MDCFG and reject a later change");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    val_u32 = 2;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_get_locked_mdcfg_num(&iopmp, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    /* MDCFG(0) and MDCFG(1) are locked now */
    val_u32 = ENTRY_PER_MD;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, &val_u32, 1) != IOPMP_ERR_REG_IS_LOCKED);
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 1, &val_u32, 1) != IOPMP_ERR_REG_IS_LOCKED);
    /* MDCFG(2) is still writable */
    val_u32 = ENTRY_PER_MD;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 2, &val_u32, 1) != IOPMP_OK);
    END_TEST();

    START_TEST("MDCFGLCK.f must be monotonically increased");
    val_u32 = 1;
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, false) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    START_TEST("Lock MDCFG with invalid arguments");
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, NULL, false) != IOPMP_ERR_INVALID_PARAMETER);
    val_u32 = CFG_MD_NUM + 1;
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, false) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Lock MDCFGLCK register and reject a later change");
    val_u32 = 4;
    ret = iopmp_lock_mdcfg(&iopmp, &val_u32, true);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_is_mdcfglck_locked(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    /* Asking for the very same state is still accepted */
    val_u32 = 4;
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, true) != IOPMP_OK);
    val_u32 = 5;
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, true) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("HWCFG3.md_entry_num APIs are rejected on MDCFG_FMT=0");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_md_entry_num(&iopmp, &val_u32) != IOPMP_ERR_NOT_SUPPORTED);
    val_u32 = 4;
    FAIL_IF(iopmp_set_md_entry_num(&iopmp, &val_u32) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    /**********************************************************************/
    /* Entry array: write, read back, and clear                           */
    /**********************************************************************/
    START_TEST("Write entries and read them back");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    ret = iopmp_encode_entry(&iopmp, &entries[0], 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    ret = iopmp_encode_entry(&iopmp, &entries[1], 1, 0x8000, 0x4000,
                             IOPMP_ENTRY_RX, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    ret = iopmp_set_entries(&iopmp, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_get_entries(&iopmp, rb_entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    for (int i = 0; i < 2; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != iopmp_entry_get_addr(&entries[i]));
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != iopmp_entry_get_cfg(&entries[i]));
    }
    END_TEST();

    START_TEST("Write and read back a single entry");
    ret = iopmp_encode_entry(&iopmp, &entries[2], 1, 0x20000, 0x10000,
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    ret = iopmp_set_entry(&iopmp, &entries[2], 5);
    FAIL_IF(ret != IOPMP_OK);
    /* Every member is written, whatever the struct held before */
    memset(&rb_entries[2], 0xFF, sizeof(rb_entries[2]));
    ret = iopmp_get_entry(&iopmp, &rb_entries[2], 5);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[2]) != iopmp_entry_get_addr(&entries[2]));
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[2]) != iopmp_entry_get_cfg(&entries[2]));
    FAIL_IF(rb_entries[2].prient_flag != IOPMP_PRIENT_ANY);
    FAIL_IF(rb_entries[2].private_data != 0);
    END_TEST();

    START_TEST("Get entries with invalid arguments");
    FAIL_IF(iopmp_get_entries(&iopmp, NULL, 0, 1) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, 0, 0) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, CFG_ENTRY_NUM, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, CFG_ENTRY_NUM - 1, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Set entries with invalid arguments");
    FAIL_IF(iopmp_set_entries(&iopmp, NULL, 0, 1) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, 0, 0) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, CFG_ENTRY_NUM, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, CFG_ENTRY_NUM - 1, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Reject a priority entry placed outside the priority range");
    entries[3] = entries[0];
    entries[3].prient_flag = IOPMP_PRIENT_PRIORITY;
    /* HWCFG2.prio_entry is 16, so entry 16 and above are non-priority */
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], 16, 1) != IOPMP_ERR_INVALID_PRIORITY);
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], 15, 1) != IOPMP_OK);
    entries[3].prient_flag = IOPMP_PRIENT_NON_PRIORITY;
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], 15, 1) != IOPMP_ERR_INVALID_PRIORITY);
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], 16, 1) != IOPMP_OK);
    END_TEST();

    START_TEST("Reject an ENTRY_CFG bit that the IOPMP does not implement");
    cfg.peis = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    entries[4] = entries[0];
    entries[5] = entries[0];
    /* sire needs HWCFG2.peis, and bit 11 is reserved */
    entries[5].cfg = entries[0].cfg | IOPMP_ENTRY_SIRE;
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[4], 0, 2) != IOPMP_ERR_INVALID_PARAMETER);
    entries[5].cfg = entries[0].cfg | ((uint32_t)1U << 11);
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[4], 0, 2) != IOPMP_ERR_INVALID_PARAMETER);
    /* Nothing of the range is written */
    FAIL_IF(iopmp_get_entry(&iopmp, rb_entries, 0) != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[0]) != 0U);
    cfg.peis = true;
    END_TEST();

    START_TEST("Report an ENTRY_CFG that the IOPMP does not take as written");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* ENTRY_CFG(0).x is hardwired to 0, although no_x and xinr are 0 */
    hardwire_addr = iopmp_dev.reg_file.entryoffset.offset + ENTRY_CFG;
    hardwire_zero_bits = IOPMP_ENTRY_X;
    entries[4] = entries[1];    /* RX */
    entries[5] = entries[0];    /* RW */
    ret = iopmp_set_entries(&iopmp, &entries[4], 0, 2);
    hardwire_addr = UINTPTR_MAX;
    FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
    /* Entry 0 keeps what the IOPMP took, and entry 1 is still written */
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, 0, 2) != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[0]) !=
            (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[1]) != entries[5].cfg);
    END_TEST();

    START_TEST("Do not report ENTRY_CFG fields that have no effect");
    /* no_w and xinr let the IOPMP hardwire w and x to 0 */
    cfg.no_w = true;
    cfg.xinr = true;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    entries[4].cfg = IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_RWX;
    FAIL_IF(iopmp_set_entry(&iopmp, &entries[4], 0) != IOPMP_OK);
    FAIL_IF(iopmp_get_entry(&iopmp, rb_entries, 0) != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[0]) !=
            (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_R));
    cfg.no_w = false;
    cfg.xinr = false;
    END_TEST();

    START_TEST("Write and read back entries through a MD");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    /* MD(2) owns entry 16 ~ 23 */
    ret = iopmp_set_entries_to_md(&iopmp, 2, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_get_entries(&iopmp, rb_entries, 2 * ENTRY_PER_MD, 2);
    FAIL_IF(ret != IOPMP_OK);
    for (int i = 0; i < 2; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != iopmp_entry_get_addr(&entries[i]));
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != iopmp_entry_get_cfg(&entries[i]));
    }
    memset(rb_entries, 0, sizeof(rb_entries));
    ret = iopmp_get_entries_from_md(&iopmp, 2, rb_entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    for (int i = 0; i < 2; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != iopmp_entry_get_addr(&entries[i]));
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != iopmp_entry_get_cfg(&entries[i]));
    }
    /* A range that ends exactly at the end of the MD */
    ret = iopmp_set_entries_to_md(&iopmp, 2, entries, ENTRY_PER_MD - 2, 2);
    FAIL_IF(ret != IOPMP_OK);
    memset(rb_entries, 0, sizeof(rb_entries));
    ret = iopmp_get_entries_from_md(&iopmp, 2, rb_entries, ENTRY_PER_MD - 2, 2);
    FAIL_IF(ret != IOPMP_OK);
    for (int i = 0; i < 2; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != iopmp_entry_get_addr(&entries[i]));
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != iopmp_entry_get_cfg(&entries[i]));
    }
    END_TEST();

    START_TEST("Write and read back a single entry through a MD");
    ret = iopmp_set_entry_to_md(&iopmp, 3, &entries[2], 1);
    FAIL_IF(ret != IOPMP_OK);
    memset(&rb_entries[2], 0, sizeof(rb_entries[2]));
    ret = iopmp_get_entry_from_md(&iopmp, 3, &rb_entries[2], 1);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[2]) != iopmp_entry_get_addr(&entries[2]));
    /* The very same entry is reachable through its global index */
    memset(&rb_entries[3], 0, sizeof(rb_entries[3]));
    ret = iopmp_get_entry(&iopmp, &rb_entries[3], 3 * ENTRY_PER_MD + 1);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[3]) != iopmp_entry_get_addr(&entries[2]));
    END_TEST();

    START_TEST("Access entries of a MD with invalid arguments");
    FAIL_IF(iopmp_set_entries_to_md(&iopmp, CFG_MD_NUM, entries, 0, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_entries_from_md(&iopmp, CFG_MD_NUM, rb_entries, 0, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    /* A MD only owns ENTRY_PER_MD entries */
    FAIL_IF(iopmp_set_entries_to_md(&iopmp, 2, entries, 0, ENTRY_PER_MD + 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_entries_from_md(&iopmp, 2, rb_entries, 0, ENTRY_PER_MD + 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_set_entries_to_md(&iopmp, 2, entries, ENTRY_PER_MD, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_entries_from_md(&iopmp, 2, rb_entries, ENTRY_PER_MD, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    /* A range must not run past the end of the MD into MD(3) */
    FAIL_IF(iopmp_set_entries_to_md(&iopmp, 2, entries, ENTRY_PER_MD - 1, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_get_entries_from_md(&iopmp, 2, rb_entries, ENTRY_PER_MD - 1, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Clear a single entry");
    ret = iopmp_clear_entry(&iopmp, 2 * ENTRY_PER_MD);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_get_entry(&iopmp, &rb_entries[0], 2 * ENTRY_PER_MD);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[0]) != 0);
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[0]) != 0);
    END_TEST();

    START_TEST("Clear all entries owned by a MD");
    ret = iopmp_set_entries_to_md(&iopmp, 2, entries, 0, 2);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_clear_entries_in_md(&iopmp, 2);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_get_entries_from_md(&iopmp, 2, rb_entries, 0, ENTRY_PER_MD);
    FAIL_IF(ret != IOPMP_OK);
    for (int i = 0; i < ENTRY_PER_MD; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != 0);
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != 0);
    }
    /* The neighbouring MD is untouched */
    ret = iopmp_get_entry(&iopmp, &rb_entries[0], 3 * ENTRY_PER_MD + 1);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[0]) != iopmp_entry_get_addr(&entries[2]));
    END_TEST();

    START_TEST("Clear entries with invalid arguments");
    FAIL_IF(iopmp_clear_entries(&iopmp, 0, CFG_ENTRY_NUM + 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_clear_entries(&iopmp, CFG_ENTRY_NUM, 1) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_clear_entries(&iopmp, CFG_ENTRY_NUM - 1, 2) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, CFG_MD_NUM) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Clearing no entry succeeds wherever it starts");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        uint32_t tops[3] = {CFG_ENTRY_NUM, 0, 0};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 3) != IOPMP_OK);
    }
    /* MD(2) owns no entry and starts at entry CFG_ENTRY_NUM */
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, 2) != IOPMP_OK);
    FAIL_IF(iopmp_clear_entries(&iopmp, CFG_ENTRY_NUM, 0) != IOPMP_OK);
    END_TEST();

    START_TEST("Count and clear a MD whose range extends past the entry array");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        uint32_t tops[3] = {CFG_ENTRY_NUM - 2, CFG_ENTRY_NUM + 2,
                            CFG_ENTRY_NUM + 4};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 3) != IOPMP_OK);
    }
    /* MD(1) owns the last two entries and two indices beyond the array */
    ret = iopmp_get_md_entry_association(&iopmp, 1, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != CFG_ENTRY_NUM - 2 || val_u32_2 != 2);
    ret = iopmp_get_md_entry_association(&iopmp, 2, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK || val_u32_2 != 0);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, CFG_ENTRY_NUM - 2, 2) != IOPMP_OK);
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, 1) != IOPMP_OK);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, CFG_ENTRY_NUM - 2, 2) != IOPMP_OK);
    for (int i = 0; i < 2; i++) {
        FAIL_IF(iopmp_entry_get_addr(&rb_entries[i]) != 0);
        FAIL_IF(iopmp_entry_get_cfg(&rb_entries[i]) != 0);
    }
    /* MD(2) lies wholly beyond the array, so there is nothing to clear */
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, 2) != IOPMP_OK);
    END_TEST();

    START_TEST("Clear the base of a TOR entry without changing its region");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x80000000, 0x1800,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    /* The base is the last entry of MD(2), and the TOR entry is in MD(3) */
    val_u32 = 3 * ENTRY_PER_MD - 1;
    FAIL_IF(iopmp_set_entries(&iopmp, entries, val_u32, 2) != IOPMP_OK);
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, 2) != IOPMP_OK);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, val_u32, 2) != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_cfg(&rb_entries[0]) != 0);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[0]) != iopmp_entry_get_addr(&entries[0]));
    /* The address goes once the TOR entry is cleared as well */
    FAIL_IF(iopmp_clear_entries(&iopmp, val_u32, 2) != IOPMP_OK);
    FAIL_IF(iopmp_get_entries(&iopmp, rb_entries, val_u32, 2) != IOPMP_OK);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[0]) != 0);
    FAIL_IF(iopmp_entry_get_addr(&rb_entries[1]) != 0);
    END_TEST();

    START_TEST("Lock entries and reject later writes");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    val_u32 = 4;
    ret = iopmp_lock_entries(&iopmp, &val_u32, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 4);
    FAIL_IF(iopmp_get_locked_entry_num(&iopmp) != 4);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, 0, 1) != IOPMP_ERR_REG_IS_LOCKED);
    FAIL_IF(iopmp_clear_entries(&iopmp, 0, 1) != IOPMP_ERR_REG_IS_LOCKED);
    FAIL_IF(iopmp_clear_entries_in_md(&iopmp, 0) != IOPMP_ERR_REG_IS_LOCKED);
    /* Entry 4 and above are still writable */
    FAIL_IF(iopmp_set_entries(&iopmp, entries, 4, 1) != IOPMP_OK);
    FAIL_IF(iopmp_clear_entries(&iopmp, 4, 1) != IOPMP_OK);
    END_TEST();

    START_TEST("ENTRYLCK.f must be monotonically increased");
    val_u32 = 2;
    FAIL_IF(iopmp_lock_entries(&iopmp, &val_u32, false) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    START_TEST("Lock entries with invalid arguments");
    FAIL_IF(iopmp_lock_entries(&iopmp, NULL, false) != IOPMP_ERR_INVALID_PARAMETER);
    val_u32 = IOPMP_ENTRY_NUM_MAX + 1U;
    FAIL_IF(iopmp_lock_entries(&iopmp, &val_u32, false) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("Lock ENTRYLCK register and reject a later change");
    val_u32 = 8;
    ret = iopmp_lock_entries(&iopmp, &val_u32, true);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_is_entrylck_locked(&iopmp) != true);
    val_u32 = 8;
    FAIL_IF(iopmp_lock_entries(&iopmp, &val_u32, true) != IOPMP_OK);
    val_u32 = 9;
    FAIL_IF(iopmp_lock_entries(&iopmp, &val_u32, true) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Report which MDs a range of entries belongs to");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    /* Entry 0 ~ 7 is exactly MD(0) */
    ret = iopmp_entries_get_belong_md(&iopmp, 0, ENTRY_PER_MD, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x1);
    /* Entry 4 ~ 11 straddles MD(0) and MD(1) */
    ret = iopmp_entries_get_belong_md(&iopmp, 4, ENTRY_PER_MD, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x3);
    /* Entry 8 ~ 31 is exactly MD(1) ~ MD(3) */
    ret = iopmp_entries_get_belong_md(&iopmp, ENTRY_PER_MD, 3 * ENTRY_PER_MD, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0xE);
    /* Entry 504 ~ 511 is beyond the last MD */
    ret = iopmp_entries_get_belong_md(&iopmp, CFG_MD_NUM * ENTRY_PER_MD,
                                      CFG_ENTRY_NUM - (CFG_MD_NUM * ENTRY_PER_MD),
                                      &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0);
    END_TEST();

    START_TEST("An empty index range belongs to no MD");
    ret = iopmp_entries_get_belong_md(&iopmp, 4, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0);
    END_TEST();

    START_TEST("A MD owning no entry is never reported as belonging");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* MD(0) owns entry 0 ~ 15, MD(1) owns entry 16 ~ 31, MD(2) onwards own
     * nothing. The table stays monotonic, so this is a proper setting */
    {
        uint32_t num_entries[CFG_MD_NUM] = {16, 16};
        FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, num_entries,
                                                     CFG_MD_NUM) != IOPMP_OK);
    }
    ret = iopmp_get_md_entry_association(&iopmp, 2, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 32);
    FAIL_IF(val_u32_2 != 0);
    /* Entry 0 ~ 31 covers MD(0) and MD(1), and no empty MD may appear */
    ret = iopmp_entries_get_belong_md(&iopmp, 0, 32, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x3);
    /* Entry 20 ~ 23 sits inside MD(1) only */
    ret = iopmp_entries_get_belong_md(&iopmp, 20, 4, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x2);
    END_TEST();

    START_TEST("A decreasing MDCFG table reports no entry, not underflow");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* The reference model keeps the MDCFG values as written, so MDCFG(2).t
     * stays 0 while MDCFG(1).t is already 32 */
    val_u32 = 16;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 0, &val_u32, 1) != IOPMP_OK);
    val_u32 = 16;
    FAIL_IF(iopmp_set_md_entry_association_multi(&iopmp, 1, &val_u32, 1) != IOPMP_OK);
    ret = iopmp_get_md_entry_association(&iopmp, 2, &val_u32, &val_u32_2);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 32);
    FAIL_IF(val_u32_2 != 0);
    ret = iopmp_entries_get_belong_md(&iopmp, 0, 32, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x3);
    END_TEST();

    START_TEST("An entry in overlapping MD ranges belongs to the lower MD");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    {
        uint32_t tops[3] = {30, 10, 40};
        FAIL_IF(libiopmp_setup_preinit_mdcfg(&iopmp, tops, 3) != IOPMP_OK);
    }
    ret = iopmp_entries_get_belong_md(&iopmp, 15, 1, &val_u64);
    FAIL_IF(ret != IOPMP_OK || val_u64 != 0x1);
    ret = iopmp_entries_get_belong_md(&iopmp, 10, 30, &val_u64);
    FAIL_IF(ret != IOPMP_OK || val_u64 != 0x5);
    END_TEST();

    START_TEST("Report belonging MDs with invalid arguments");
    FAIL_IF(iopmp_entries_get_belong_md(&iopmp, CFG_ENTRY_NUM, 1, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_entries_get_belong_md(&iopmp, CFG_ENTRY_NUM - 1, 2, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_entries_get_belong_md(&iopmp, 0, 1, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    /**********************************************************************/
    /* iopmp_encode_entry() rejections                                    */
    /**********************************************************************/
    START_TEST("Encode entry with invalid arguments");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_encode_entry(&iopmp, NULL, 1, 0x1000, 0x1000, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 0, 0x1000, 0x1000, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000, IOPMP_ENTRY_R, 0, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    /* The granularity is 4 bytes, so a 2-byte region is not encodable */
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 2, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1002, 4, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Encode a TOR region needing two entries");
    /* 0x1000 ~ 0x2800 is not a NAPOT region */
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x1000, 0x1800, IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_OFF | IOPMP_ENTRY_R));
    FAIL_IF(entries[0].addr != (0x1000 >> 2));
    FAIL_IF(entries[1].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    FAIL_IF(entries[1].addr != (0x2800 >> 2));
    /* ... but only if the caller offers room for two entries */
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1800, IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    START_TEST("Encode the first TOR entry");
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0, 0x1800,
                             IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    FAIL_IF(entries[0].addr != (0x1800 >> 2));
    /* The first TOR entry must start from address 0 */
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1800,
                               IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    START_TEST("Encode entry with FORCE_OFF and a TOR flag");
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0, 0x1800,
                               IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_FORCE_OFF |
                               IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 2, 0x1000, 0x1000,
                               IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_FORCE_OFF |
                               IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_INVALID_PARAMETER);
    /* FIRST_TOR and FORCE_TOR together encode a NAPOT-able region as TOR entry 0 */
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0, 0x1000,
                             IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_FORCE_TOR |
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_TOR | IOPMP_ENTRY_R));
    FAIL_IF(entries[0].addr != (0x1000 >> 2));
    END_TEST();

    START_TEST("Encode entry carrying the priority software flags");
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_R | IOPMP_ENTRY_PRIO, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    FAIL_IF(entries[0].prient_flag != IOPMP_PRIENT_PRIORITY);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_R | IOPMP_ENTRY_NON_PRIO, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    FAIL_IF(entries[0].prient_flag != IOPMP_PRIENT_NON_PRIORITY);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x1000, 0x1800,
                             IOPMP_ENTRY_R | IOPMP_ENTRY_PRIO, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    /* The OFF base of a TOR pair does not carry the flag */
    FAIL_IF(entries[0].prient_flag != IOPMP_PRIENT_ANY);
    FAIL_IF(entries[1].prient_flag != IOPMP_PRIENT_PRIORITY);
    END_TEST();

    START_TEST("Set a non-priority TOR entry whose base is a priority entry");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x1000, 0x1800,
                             IOPMP_ENTRY_R | IOPMP_ENTRY_NON_PRIO, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    /* Entry 16 is the first non-priority entry */
    FAIL_IF(iopmp_set_entries(&iopmp, entries, 15, 2) != IOPMP_OK);
    FAIL_IF(iopmp_set_entries(&iopmp, entries, 14, 2) != IOPMP_ERR_INVALID_PRIORITY);
    END_TEST();

    START_TEST("Reject a TOR region whose top cannot be encoded");
    /* Without ENTRY_ADDRH, ENTRY_ADDR holds tops up to 0x3FFFFFFFC only */
    cfg.addrh_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x3FFFFD000ULL, 0x2FFC,
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    FAIL_IF(entries[1].addr != 0xFFFFFFFFULL);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 2, 0x3FFFFD000ULL, 0x3000,
                               IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 2, 0x3FFFFF000ULL, 0x1000,
                               IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 1, 0, 0x400000000ULL,
                               IOPMP_ENTRY_FIRST_TOR | IOPMP_ENTRY_FORCE_TOR |
                               IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_OUT_OF_BOUNDS);
    /* With ENTRY_ADDRH, the same top fits, and so does a top of 2^64 */
    cfg.addrh_en = true;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0x3FFFFF000ULL, 0x1000,
                             IOPMP_ENTRY_FORCE_TOR | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    FAIL_IF(entries[1].addr != (0x400000000ULL >> 2));
    ret = iopmp_encode_entry(&iopmp, entries, 2, 0xFFFFFFFFFFFFD000ULL, 0x3000,
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 2);
    FAIL_IF(entries[1].addr != ((uint64_t)1 << 62));
    /* A top past 2^64 never fits */
    FAIL_IF(iopmp_encode_entry(&iopmp, entries, 2, 0xFFFFFFFFFFFFF000ULL, 0x2000,
                               IOPMP_ENTRY_R, 0, &num_encoded) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    /**********************************************************************/
    /* ERR_CFG and the error capture record                               */
    /**********************************************************************/
    START_TEST("Report a hardwired ERR_CFG.ie that ignores the write");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* Lock ERR_CFG behind libiopmp's back, as if ie were hardwired to 0 */
    write_register(&iopmp_dev, ERR_CFG_OFFSET,
                   read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) | 0x1, 4); /* l = 1 */
    FAIL_IF(iopmp_set_global_intr(&iopmp, true) != IOPMP_ERR_ILLEGAL_VALUE);
    FAIL_IF((read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x2) != 0);    /* ie */
    FAIL_IF(iopmp_get_global_intr(&iopmp) != false);
    END_TEST();

    START_TEST("Program every ERR_CFG field and read it back");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_set_global_intr(&iopmp, true) != IOPMP_OK);
    FAIL_IF(iopmp_get_global_intr(&iopmp) != true);
    /* Setting the very same value again short-circuits */
    FAIL_IF(iopmp_set_global_intr(&iopmp, true) != IOPMP_OK);
    val_bool = true;
    FAIL_IF(iopmp_set_global_err_resp(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_get_global_err_resp(&iopmp) != true);
    FAIL_IF(iopmp_set_global_err_resp(&iopmp, &val_bool) != IOPMP_OK);
    val_bool = true;
    FAIL_IF(iopmp_set_msi_sel(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_get_msi_sel(&iopmp) != true);
    FAIL_IF(iopmp_set_msi_sel(&iopmp, &val_bool) != IOPMP_OK);
    val_bool = true;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_get_stall_violation_en(&iopmp) != true);
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_OK);
    END_TEST();

    START_TEST("Program ERR_CFG fields with invalid arguments");
    FAIL_IF(iopmp_set_global_err_resp(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_msi_sel(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Program the MSI address and data");
    val_u64 = 0x8000;
    val_u16 = 0x8F;
    ret = iopmp_set_msi_info(&iopmp, &val_u64, &val_u16);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8000);
    FAIL_IF(val_u16 != 0x8F);
    ret = iopmp_get_msi_addr(&iopmp, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8000);
    ret = iopmp_get_msi_data(&iopmp, &val_u16);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u16 != 0x8F);
    /* Programming the same information again short-circuits */
    FAIL_IF(iopmp_set_msi_info(&iopmp, &val_u64, &val_u16) != IOPMP_OK);
    END_TEST();

    START_TEST("Program the MSI information with invalid arguments");
    FAIL_IF(iopmp_get_msi_addr(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_msi_data(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_msi_info(&iopmp, NULL, &val_u16) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_set_msi_info(&iopmp, &val_u64, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    /* ERR_CFG.msidata only holds 11 bits */
    val_u64 = 0x8000;
    val_u16 = 0x800;
    FAIL_IF(iopmp_set_msi_info(&iopmp, &val_u64, &val_u16) != IOPMP_ERR_NOT_SUPPORTED);
    END_TEST();

    START_TEST("Query the MSI write error flag");
    ret = iopmp_get_and_clear_msi_werr(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    FAIL_IF(iopmp_get_and_clear_msi_werr(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Do not clear the MSI write error flag if it was read as 0");
    watch_addr = ERR_INFO_OFFSET;
    watch_hits = 0;
    ret = iopmp_get_and_clear_msi_werr(&iopmp, &val_bool);
    watch_addr = UINTPTR_MAX;
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    /* A write could clear an error raised after the read */
    FAIL_IF(watch_hits != 0);
    END_TEST();

    START_TEST("Query the pending interrupt");
    val_bool = true;
    ret = iopmp_check_pending_interrupt(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    FAIL_IF(iopmp_check_pending_interrupt(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Capture an error when the record is empty");
    FAIL_IF(iopmp_capture_error(&iopmp, &err_report, false) != IOPMP_ERR_NOT_EXIST);
    FAIL_IF(iopmp_capture_error(&iopmp, NULL, false) != IOPMP_ERR_INVALID_PARAMETER);
    iopmp_invalidate_error(&iopmp);
    END_TEST();

    START_TEST("Lock ERR_CFG and reject later changes");
    iopmp_lock_err_cfg(&iopmp);
    FAIL_IF(iopmp_is_err_cfg_locked(&iopmp) != true);
    /* Locking again is accepted */
    iopmp_lock_err_cfg(&iopmp);
    FAIL_IF(iopmp_set_global_intr(&iopmp, false) != IOPMP_ERR_REG_IS_LOCKED);
    val_bool = false;
    FAIL_IF(iopmp_set_global_err_resp(&iopmp, &val_bool) != IOPMP_ERR_REG_IS_LOCKED);
    val_bool = false;
    FAIL_IF(iopmp_set_msi_sel(&iopmp, &val_bool) != IOPMP_ERR_REG_IS_LOCKED);
    val_bool = false;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_ERR_REG_IS_LOCKED);
    val_u64 = 0x9000;
    val_u16 = 0x90;
    FAIL_IF(iopmp_set_msi_info(&iopmp, &val_u64, &val_u16) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Read every field of a captured error report");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    /* RRID(2) is associated with MD(3), whose entries stay all OFF, so any
     * transaction from RRID(2) hits no rule */
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);
    FAIL_IF(iopmp_get_enable(&iopmp) != true);
    /* Enabling again short-circuits */
    iopmp_set_enable(&iopmp);

    receiver_port(2, 364, 0, 0, READ_ACCESS, 0, &iopmp_trans_req);
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF(iopmp_trans_rsp.status != IOPMP_ERROR);

    ret = iopmp_capture_error(&iopmp, &err_report, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_err_report_get_addr(&err_report) != (364 >> 2));
    FAIL_IF(iopmp_err_report_get_rrid(&err_report) != 2);
    FAIL_IF(iopmp_err_report_get_ttype(&err_report) != IOPMP_TTYPE_READ);
    FAIL_IF(iopmp_err_report_get_etype(&err_report) != IOPMP_ETYPE_NOT_HIT);
    FAIL_IF(iopmp_err_report_is_no_hit(&err_report) != true);
    FAIL_IF(iopmp_err_report_is_part_hit(&err_report) != false);
    FAIL_IF(iopmp_err_report_get_msi_werr(&err_report) != false);
    FAIL_IF(iopmp_err_report_get_svc(&err_report) != false);
    /* ERR_REQID.eid is implementation defined. Cross-check it against the
     * register the reference model exposes rather than a magic number */
    val_u32 = read_register(&iopmp_dev, ERR_REQID_OFFSET, 4) >> 16;
    FAIL_IF(iopmp_err_report_get_eid(&err_report) != val_u32);
    END_TEST();

    START_TEST("Capturing an error can invalidate the record");
    /* The record is still valid because the previous capture did not clear it */
    ret = iopmp_capture_error(&iopmp, &err_report, true);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_capture_error(&iopmp, &err_report, false) != IOPMP_ERR_NOT_EXIST);
    END_TEST();

    START_TEST("Error capture APIs when no_err_rec is set");
    /* MFR and ERR_REQID.eid both depend on the error capture record */
    cfg.no_err_rec = true;
    cfg.mfr_en = false;
    cfg.imp_err_reqid_eid = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_support_mfr(&iopmp) != false);
    FAIL_IF(iopmp_capture_error(&iopmp, &err_report, false) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_mfr_get_sv_window(&iopmp, &val_u16, &val_u16) != IOPMP_ERR_NOT_SUPPORTED);
    /* ERR_INFO.v still flags the interrupt, and software still clears it */
    FAIL_IF(program_full_mdcfg_table(&iopmp) != 0);
    ret = iopmp_set_rrid_md_association(&iopmp, 2, 0x8, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_set_global_intr(&iopmp, true) != IOPMP_OK);
    iopmp_set_enable(&iopmp);
    receiver_port(2, 364, 0, 0, READ_ACCESS, 0, &iopmp_trans_req);
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    FAIL_IF(iopmp_trans_rsp.status != IOPMP_ERROR);
    FAIL_IF(intrpt != 1);
    FAIL_IF(iopmp_check_pending_interrupt(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != true);
    iopmp_invalidate_error(&iopmp);
    FAIL_IF(iopmp_check_pending_interrupt(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(val_bool != false);
    cfg.no_err_rec = false;
    cfg.mfr_en = true;
    cfg.imp_err_reqid_eid = true;
    END_TEST();

    /**********************************************************************/
    /* Programmable HWCFG2.prio_entry and HWCFG3.rrid_transl              */
    /**********************************************************************/
    START_TEST("Program the number of priority entries");
    cfg.prio_ent_prog = true;
    cfg.rrid_transl_prog = true;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_support_programmable_prio_entry(&iopmp) != true);
    val_u16 = 32;
    ret = iopmp_set_prio_entry_num(&iopmp, &val_u16);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u16 != 32);
    FAIL_IF(iopmp_get_prio_entry_num(&iopmp) != 32);
    FAIL_IF(iopmp_set_prio_entry_num(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Lock the number of priority entries");
    ret = iopmp_lock_prio_entry_num(&iopmp);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_get_support_programmable_prio_entry(&iopmp) != false);
    /* Locking again short-circuits */
    FAIL_IF(iopmp_lock_prio_entry_num(&iopmp) != IOPMP_OK);
    val_u16 = 8;
    FAIL_IF(iopmp_set_prio_entry_num(&iopmp, &val_u16) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("Program the RRID tagged to outgoing transactions");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_get_rrid_transl_prog(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_get_rrid_transl_prog(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    val_u16 = 7;
    ret = iopmp_set_rrid_transl(&iopmp, &val_u16);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u16 != 7);
    ret = iopmp_get_rrid_transl(&iopmp, &val_u16);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u16 != 7);
    FAIL_IF(iopmp_set_rrid_transl(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_get_rrid_transl(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Lock the RRID tagged to outgoing transactions");
    ret = iopmp_lock_rrid_transl(&iopmp);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_get_rrid_transl_prog(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != false);
    /* Locking again short-circuits */
    FAIL_IF(iopmp_lock_rrid_transl(&iopmp) != IOPMP_OK);
    val_u16 = 9;
    FAIL_IF(iopmp_set_rrid_transl(&iopmp, &val_u16) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("prio_entry APIs when non-priority entries are unsupported");
    cfg.non_prio_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u16 = 32;
    FAIL_IF(iopmp_set_prio_entry_num(&iopmp, &val_u16) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_lock_prio_entry_num(&iopmp) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_get_prio_entry_num(&iopmp) != CFG_ENTRY_NUM);
    END_TEST();

    START_TEST("Ignore prio_entry and prio_ent_prog when non_prio_en is 0");
    /* Both fields are don't-care then */
    iopmp_dev.reg_file.hwcfg2.prio_entry = 8;
    iopmp_dev.reg_file.hwcfg2.prio_ent_prog = 1;
    FAIL_IF(iopmp_init(&iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_get_prio_entry_num(&iopmp) != CFG_ENTRY_NUM);
    FAIL_IF(iopmp_get_support_programmable_prio_entry(&iopmp) != false);
    entries[3].prient_flag = IOPMP_PRIENT_PRIORITY;
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], CFG_ENTRY_NUM - 1, 1) != IOPMP_OK);
    entries[3].prient_flag = IOPMP_PRIENT_NON_PRIORITY;
    FAIL_IF(iopmp_set_entries(&iopmp, &entries[3], CFG_ENTRY_NUM - 1, 1) != IOPMP_ERR_INVALID_PRIORITY);
    cfg.non_prio_en = true;
    END_TEST();

    START_TEST("rrid_transl APIs when tagging is unsupported");
    cfg.rrid_transl_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_rrid_transl_prog(&iopmp, &val_bool) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_get_rrid_transl(&iopmp, &val_u16) != IOPMP_ERR_NOT_SUPPORTED);
    val_u16 = 7;
    FAIL_IF(iopmp_set_rrid_transl(&iopmp, &val_u16) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_lock_rrid_transl(&iopmp) != IOPMP_ERR_NOT_SUPPORTED);
    cfg.rrid_transl_en = true;
    cfg.prio_ent_prog = false;
    cfg.rrid_transl_prog = false;
    END_TEST();

    /**********************************************************************/
    /* Stalling transactions                                              */
    /**********************************************************************/
    START_TEST("Stall and resume transactions by MD");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* Nothing is stalled yet */
    FAIL_IF(iopmp_transactions_are_stalled(&iopmp, false, &val_bool) != IOPMP_ERR_NOT_EXIST);
    FAIL_IF(iopmp_resume_transactions(&iopmp, false) != IOPMP_ERR_NOT_ALLOWED);
    val_u64 = 0x8;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true);
    FAIL_IF(ret != IOPMP_OK);
    /* The stall was requested with polling, so it has taken effect */
    val_bool = false;
    ret = iopmp_transactions_are_stalled(&iopmp, false, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    /* MDSTALL can only be written once before a resume */
    val_u64 = 0x8;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, false) != IOPMP_ERR_NOT_ALLOWED);
    FAIL_IF(iopmp_transactions_are_resumed(&iopmp, false, &val_bool) != IOPMP_ERR_NOT_EXIST);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    val_bool = false;
    ret = iopmp_transactions_are_resumed(&iopmp, false, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_resume_transactions(&iopmp, false) != IOPMP_ERR_NOT_ALLOWED);
    END_TEST();

    START_TEST("Refuse to change stall_violation_en while stalling");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_bool = true;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_OK);
    val_u64 = 0x8;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true);
    FAIL_IF(ret != IOPMP_OK);
    val_bool = false;
    ret = iopmp_set_stall_violation_en(&iopmp, &val_bool);
    FAIL_IF(ret != IOPMP_ERR_NOT_ALLOWED);
    /* ERR_CFG.stall_violation_en is bit 4 */
    FAIL_IF((read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x10) == 0);
    FAIL_IF(iopmp_get_stall_violation_en(&iopmp) != true);
    /* Asking for the current value writes nothing */
    val_bool = true;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    val_bool = false;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_OK);
    FAIL_IF((read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x10) != 0);
    FAIL_IF(iopmp_get_stall_violation_en(&iopmp) != false);
    END_TEST();

    START_TEST("Probe which MDs MDSTALL can select");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_probe_stall_by_md(&iopmp, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != (((uint64_t)1 << CFG_MD_NUM) - 1));
    /* The probe must not leave anything stalled */
    val_u64 = 0x8;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true) != IOPMP_OK);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    END_TEST();

    START_TEST("Probe reports only the implemented MDs");
    cfg.md_num = 8;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_probe_stall_by_md(&iopmp, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0xFF);
    /* The probe result is cached, so an unselectable MD is now rejected
     * without writing MDSTALL at all */
    val_u64 = 0x100;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, false);
    FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
    FAIL_IF(val_u64 != 0);          /* none of the request was selectable */
    FAIL_IF(read_register(&iopmp_dev, MDSTALL_OFFSET, 4) != 0);
    /* ... and the rejection left nothing stalled, so a legal one still works */
    val_u64 = 0x81;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true) != IOPMP_OK);
    FAIL_IF(val_u64 != 0x81);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    cfg.md_num = CFG_MD_NUM;
    END_TEST();

    START_TEST("Stall a partially selectable MD bitmap");
    cfg.md_num = 8;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_probe_stall_by_md(&iopmp, &val_u64) != IOPMP_OK);
    /* Bit 3 is selectable, bit 9 is not */
    val_u64 = 0x208;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, false);
    FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
    FAIL_IF(val_u64 != 0x8);        /* the selectable subset is reported */
    cfg.md_num = CFG_MD_NUM;
    END_TEST();

    START_TEST("Probe MDSTALL with invalid arguments");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_probe_stall_by_md(&iopmp, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, NULL, false, false) != IOPMP_ERR_INVALID_PARAMETER);
    /* Probing in the middle of a stall is not allowed */
    val_u64 = 0x8;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true) != IOPMP_OK);
    FAIL_IF(iopmp_probe_stall_by_md(&iopmp, &val_u64) != IOPMP_ERR_NOT_ALLOWED);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    END_TEST();

    START_TEST("Poll the stall status with invalid arguments");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = 0x8;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true) != IOPMP_OK);
    FAIL_IF(iopmp_transactions_are_stalled(&iopmp, false, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    FAIL_IF(iopmp_transactions_are_resumed(&iopmp, false, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    END_TEST();

    START_TEST("Stall transactions with the exempt flag");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = 0x8;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, true, false);
    FAIL_IF(ret != IOPMP_OK);
    /* MDSTALL.is_busy shares bit 0 with MDSTALL.exempt, but reads 0 though
     * exempt was written to 1 */
    val_bool = false;
    ret = iopmp_transactions_are_stalled(&iopmp, false, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    FAIL_IF(iopmp_resume_transactions(&iopmp, false) != IOPMP_OK);
    END_TEST();

    START_TEST("Take over a stall left in MDSTALL at initialization");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* Earlier software selected MD 3 and did not resume */
    write_register(&iopmp_dev, MDSTALL_OFFSET, 0x8 << 1, 4);
    FAIL_IF(iopmp_init(&iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    val_bool = false;
    ret = iopmp_transactions_are_stalled(&iopmp, false, &val_bool);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_bool != true);
    val_u64 = 0x1;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, false);
    FAIL_IF(ret != IOPMP_ERR_NOT_ALLOWED);
    FAIL_IF(read_register(&iopmp_dev, MDSTALL_OFFSET, 4) != (0x8 << 1));
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    FAIL_IF(read_register(&iopmp_dev, MDSTALL_OFFSET, 4) != 0);
    END_TEST();

    START_TEST("Take over a stall left in MDSTALLH at initialization");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* Earlier software selected MD 40 only, so MDSTALL.md stays zero */
    write_register(&iopmp_dev, MDSTALLH_OFFSET, 1U << (40 - 31), 4);
    write_register(&iopmp_dev, MDSTALL_OFFSET, 0, 4);
    FAIL_IF(iopmp_init(&iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    FAIL_IF(read_register(&iopmp_dev, MDSTALLH_OFFSET, 4) != 0);
    END_TEST();

    START_TEST("Take over a stall of every RRID left at initialization");
    uint32_t stat;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    /* exempt=1 with no MD selected stalls every RRID, yet MDSTALL reads 0 */
    write_register(&iopmp_dev, MDSTALL_OFFSET, 0x1, 4);
    FAIL_IF(read_register(&iopmp_dev, MDSTALL_OFFSET, 4) != 0);
    FAIL_IF(iopmp_init(&iopmp, 0, cfg.srcmd_fmt, cfg.mdcfg_fmt,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    val_u32 = 5;
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_NOT_STALLED);
    END_TEST();

    START_TEST("Stall a MD above 31 so that MDSTALLH is used");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = (uint64_t)1 << 40;
    ret = iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != ((uint64_t)1 << 40));
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    END_TEST();

    START_TEST("Cherry pick a RRID with invalid arguments");
    val_u32 = CFG_RRID_NUM;
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, NULL, true, &stat) != IOPMP_ERR_INVALID_PARAMETER);
    val_u32 = 2;
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    val_u32 = 2;
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_NOT_STALLED);
    END_TEST();

    START_TEST("Cherry pick a RRID only during a stall");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u32 = 2;
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat) != IOPMP_ERR_NOT_ALLOWED);
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_NOT_STALLED);
    /* Stall no MD, so that only the picked RRID is stalled */
    val_u64 = 0;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, true) != IOPMP_OK);
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat) != IOPMP_OK);
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_STALLED);
    FAIL_IF(iopmp_resume_transactions(&iopmp, true) != IOPMP_OK);
    FAIL_IF(iopmp_query_stall_stat_by_rrid(&iopmp, &val_u32, &stat) != IOPMP_OK);
    FAIL_IF(stat != IOPMP_RRIDSCP_STAT_NOT_STALLED);
    END_TEST();

    START_TEST("Stall APIs when stalling is unsupported");
    /* RRIDSCP and the stall buffer both depend on the stall feature */
    cfg.stall_en = false;
    cfg.imp_rridscp = false;
    cfg.imp_stall_buffer = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_support_stall_by_rrid(&iopmp) != false);
    FAIL_IF(iopmp_get_support_stall(&iopmp) != false);
    val_u64 = 0x8;
    FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp, &val_u64, false, false) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_resume_transactions(&iopmp, false) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_transactions_are_stalled(&iopmp, false, &val_bool) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_transactions_are_resumed(&iopmp, false, &val_bool) != IOPMP_ERR_NOT_SUPPORTED);
    val_u32 = 2;
    FAIL_IF(iopmp_stall_cherry_pick_rrid(&iopmp, &val_u32, true, &stat) != IOPMP_ERR_NOT_SUPPORTED);
    val_bool = true;
    FAIL_IF(iopmp_set_stall_violation_en(&iopmp, &val_bool) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_probe_stall_by_md(&iopmp, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    cfg.stall_en = true;
    cfg.imp_rridscp = true;
    cfg.imp_stall_buffer = true;
    END_TEST();

    /**********************************************************************/
    /* SPS extension                                                      */
    /**********************************************************************/
    START_TEST("Set and get all SPS permissions of a RRID at once");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_support_sps(&iopmp) != true);
    ret = iopmp_sps_set_rrid_md_rwx(&iopmp, 2,
                                    0x8, 0,     /* read  */
                                    0x18, 0,    /* write */
                                    0x28, 0,    /* fetch */
                                    &val_u64, &val_u64_2, &val_u64_3);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    FAIL_IF(val_u64_2 != 0x18);
    FAIL_IF(val_u64_3 != 0x28);
    ret = iopmp_sps_get_rrid_md_rwx(&iopmp, 2, &val_u64, &val_u64_2, &val_u64_3);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    FAIL_IF(val_u64_2 != 0x18);
    FAIL_IF(val_u64_3 != 0x28);
    END_TEST();

    START_TEST("Get each SPS permission of a RRID individually");
    ret = iopmp_sps_get_rrid_md_read(&iopmp, 2, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x8);
    ret = iopmp_sps_get_rrid_md_write(&iopmp, 2, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x18);
    ret = iopmp_sps_get_rrid_md_insn_fetch(&iopmp, 2, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x28);
    END_TEST();

    START_TEST("Clear SPS permissions of a RRID");
    ret = iopmp_sps_set_rrid_md_rwx(&iopmp, 2,
                                    0, 0x8,     /* read  */
                                    0, 0x10,    /* write */
                                    0, 0x20,    /* fetch */
                                    &val_u64, &val_u64_2, &val_u64_3);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0);
    FAIL_IF(val_u64_2 != 0x8);
    FAIL_IF(val_u64_3 != 0x8);
    END_TEST();

    START_TEST("SPS permissions after a mismatch are cleared but not set");
    hardwire_zero_bits = 0x8 << 1;
    /* SRCMD_R(2) cannot select MD(3): W is still cleared */
    hardwire_addr = SRCMD_TABLE_BASE_OFFSET + (2 * SRCMD_REG_STRIDE) + SRCMD_R;
    ret = iopmp_sps_set_rrid_md_rwx(&iopmp, 2, 0x8, 0, 0x10, 0x8, 0x10, 0,
                                    &val_u64, &val_u64_2, &val_u64_3);
    FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
    FAIL_IF(val_u64 != 0 || val_u64_2 != 0 || val_u64_3 != 0x8);
    /* SRCMD_W(2) cannot select MD(3): X is still cleared */
    hardwire_addr = SRCMD_TABLE_BASE_OFFSET + (2 * SRCMD_REG_STRIDE) + SRCMD_W;
    ret = iopmp_sps_set_rrid_md_rwx(&iopmp, 2, 0, 0, 0x8, 0, 0x10, 0x8,
                                    &val_u64, &val_u64_2, &val_u64_3);
    FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
    FAIL_IF(val_u64 != 0 || val_u64_2 != 0 || val_u64_3 != 0);
    hardwire_addr = UINTPTR_MAX;
    END_TEST();

    START_TEST("SPS APIs with invalid arguments");
    FAIL_IF(iopmp_sps_get_rrid_md_read(&iopmp, CFG_RRID_NUM, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_get_rrid_md_write(&iopmp, CFG_RRID_NUM, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_get_rrid_md_insn_fetch(&iopmp, CFG_RRID_NUM, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_get_rrid_md_read(&iopmp, 2, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_sps_set_rrid_md_read(&iopmp, CFG_RRID_NUM, 0x8, 0, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, NULL) != IOPMP_ERR_INVALID_PARAMETER);
    FAIL_IF(iopmp_sps_set_rrid_md_read(&iopmp, 2, (uint64_t)1 << CFG_MD_NUM, 0, &val_u64) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_get_rrid_md_rwx(&iopmp, CFG_RRID_NUM, &val_u64, &val_u64_2, &val_u64_3) != IOPMP_ERR_OUT_OF_BOUNDS);
    FAIL_IF(iopmp_sps_set_rrid_md_rwx(&iopmp, CFG_RRID_NUM, 0x8, 0, 0x8, 0, 0x8, 0,
                                      &val_u64, &val_u64_2, &val_u64_3) != IOPMP_ERR_OUT_OF_BOUNDS);
    END_TEST();

    START_TEST("SPS APIs are rejected when a MD is locked by MDLCK");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u64 = 0x8;
    FAIL_IF(iopmp_lock_md(&iopmp, &val_u64, false) != IOPMP_OK);
    FAIL_IF(iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64) != IOPMP_ERR_REG_IS_LOCKED);
    END_TEST();

    START_TEST("SPS APIs when the extension is unsupported");
    cfg.sps_en = false;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_support_sps(&iopmp) != false);
    FAIL_IF(iopmp_sps_get_rrid_md_read(&iopmp, 2, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_get_rrid_md_write(&iopmp, 2, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_get_rrid_md_insn_fetch(&iopmp, 2, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_set_rrid_md_read(&iopmp, 2, 0x8, 0, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_set_rrid_md_write(&iopmp, 2, 0x8, 0, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_set_rrid_md_insn_fetch(&iopmp, 2, 0x8, 0, &val_u64) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_get_rrid_md_rwx(&iopmp, 2, &val_u64, &val_u64_2, &val_u64_3) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_sps_set_rrid_md_rwx(&iopmp, 2, 0x8, 0, 0x8, 0, 0x8, 0,
                                      &val_u64, &val_u64_2, &val_u64_3) != IOPMP_ERR_NOT_SUPPORTED);
    cfg.sps_en = true;
    END_TEST();

    /**********************************************************************/
    /* APIs belonging to other SRCMD/MDCFG formats                        */
    /**********************************************************************/
    START_TEST("SRCMD_FMT=2 APIs are rejected on the Full Model");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_bool = true;
    val_bool_2 = true;
    FAIL_IF(iopmp_set_md_permission(&iopmp, 2, 0, &val_bool, &val_bool_2) != IOPMP_ERR_NOT_SUPPORTED);
    IOPMP_SRCMD_PERM_CFG_SET_DIRECT(&perm_cfg, 0x3, 0x1);
    FAIL_IF(iopmp_set_md_permission_multi(&iopmp, 0, &perm_cfg) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_lock_srcmd_table_fmt_2(&iopmp, 0) != IOPMP_ERR_NOT_SUPPORTED);
    FAIL_IF(iopmp_is_srcmd_table_fmt_2_locked(&iopmp, 0, &val_bool) != IOPMP_ERR_NOT_SUPPORTED);
    END_TEST();

    /**********************************************************************/
    /* Initialization rejections                                          */
    /**********************************************************************/
    START_TEST("Detect granularity when the leading entries are in use");
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    val_u32 = iopmp_get_granularity(&iopmp);
    /* Occupy entry 0 ~ 3 so that the probe has to skip over them */
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    for (uint32_t i = 0; i < 4; i++)
        FAIL_IF(iopmp_set_entry(&iopmp, entries, i) != IOPMP_OK);
    /* Re-initializing must still detect the very same granularity */
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != val_u32);
    FAIL_IF(val_u32 != iopmp_dev.granularity);
    END_TEST();

    START_TEST("Detect granularity without moving the base of a TOR entry");
    reset_iopmp(&iopmp_dev, &cfg);
    /* Entry 0 reads as zero and is the base of TOR entry 1 */
    configure_entry_n(&iopmp_dev, ENTRY_ADDR, 1, 0x80000000U >> 2, 4);
    configure_entry_n(&iopmp_dev, ENTRY_CFG, 1, R | W | TOR, 4);
    watch_addr = iopmp_dev.reg_file.entryoffset.offset + ENTRY_ADDR;
    watch_hits = 0;
    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    watch_addr = UINTPTR_MAX;
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(watch_hits != 0);
    FAIL_IF(iopmp_get_granularity(&iopmp) != iopmp_dev.granularity);
    END_TEST();

    START_TEST("Do not probe granularity on an entry that holds an address");
    /* At G=1 an OFF entry reads ENTRY_ADDR bit 0 as zero, but keeps it */
    cfg.granularity = 8;
    reset_iopmp(&iopmp_dev, &cfg);
    for (uint32_t i = 0; i < CFG_ENTRY_NUM; i++)
        configure_entry_n(&iopmp_dev, ENTRY_ADDR, i, (1U << 29) | 1U, 4);
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != 0U);
    /* NAPOT shows the bit that a write-back would have cleared */
    configure_entry_n(&iopmp_dev, ENTRY_CFG, 0, NAPOT, 4);
    FAIL_IF(read_entry_n(&iopmp_dev, ENTRY_ADDR, 0, 4) != ((1U << 29) | 1U));
    cfg.granularity = MIN_GRANULARITY;
    END_TEST();

    START_TEST("Encode an entry with a granularity of 4 GiB");
    cfg.granularity = (uint64_t)1 << 32;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != iopmp_dev.granularity);
    /* An entry for a smaller region would permit the whole granule */
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x800000000, 0x1000,
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_ERR_INVALID_PARAMETER);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x800000000, cfg.granularity,
                             IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    cfg.granularity = MIN_GRANULARITY;
    END_TEST();

    START_TEST("Do not encode an entry if the granularity exceeds 64 bits");
    cfg.granularity = (uint64_t)1 << 63;
    /* ENTRY_ADDRH(0) keeps only address[65:64] */
    hardwire_addr = cfg.entryoffset + 4;
    hardwire_zero_bits = 0x1 << 29;
    ret = libiopmp_setup(&iopmp, &cfg);
    hardwire_addr = UINTPTR_MAX;
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != 0);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0, 0x1000, IOPMP_ENTRY_R, 0,
                             &num_encoded);
    FAIL_IF(ret != IOPMP_ERR_NOT_AVAILABLE);
    cfg.granularity = MIN_GRANULARITY;
    END_TEST();

    START_TEST("Initialize when every unlocked entry is in use");
    /* A small entry array so that every entry can be occupied */
    cfg.entry_num = 8;
    cfg.prio_entry = 4;
    FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);
    for (uint32_t i = 0; i < 8; i++)
        FAIL_IF(iopmp_set_entry(&iopmp, entries, i) != IOPMP_OK);
    /* Nothing is left to probe, but the instance still comes up */
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_is_initialized(&iopmp) != true);
    FAIL_IF(iopmp_get_granularity(&iopmp) != 0);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_ERR_NOT_AVAILABLE);
    /* Freeing an entry and initializing again recovers the granularity */
    FAIL_IF(iopmp_clear_entries(&iopmp, 7, 1) != IOPMP_OK);
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_get_granularity(&iopmp) != iopmp_dev.granularity);
    cfg.entry_num = CFG_ENTRY_NUM;
    cfg.prio_entry = 16;
    END_TEST();

    START_TEST("Initialize when ENTRYLCK.f prelocks every entry");
    FAIL_IF(reset_iopmp(&iopmp_dev, &cfg) != 0);
    /* f >= entry_num locks every entry. A reset value may do the same */
    write_register(&iopmp_dev, ENTRYLCK_OFFSET, (CFG_ENTRY_NUM << 1) | 1, 4);
    memset(&iopmp, 0, sizeof(iopmp));
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    FAIL_IF(iopmp_is_initialized(&iopmp) != true);
    FAIL_IF(iopmp_is_entrylck_locked(&iopmp) != true);
    FAIL_IF(iopmp_get_granularity(&iopmp) != 0);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 0x1000, 0x1000,
                             IOPMP_ENTRY_RW, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_ERR_NOT_AVAILABLE);
    END_TEST();

    START_TEST("Lock with an f above the number of MDs or entries");
    cfg.md_num = 8;
    FAIL_IF(reset_iopmp(&iopmp_dev, &cfg) != 0);
    write_register(&iopmp_dev, MDCFGLCK_OFFSET, 20 << 1, 4);
    write_register(&iopmp_dev, ENTRYLCK_OFFSET, 1000 << 1, 4);
    memset(&iopmp, 0, sizeof(iopmp));
    FAIL_IF(iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                       IOPMP_IMPID_NOT_SPECIFIED) != IOPMP_OK);
    val_u32 = IOPMP_MD_NUM_MAX;
    FAIL_IF(iopmp_lock_mdcfg(&iopmp, &val_u32, true) != IOPMP_OK);
    FAIL_IF(read_register(&iopmp_dev, MDCFGLCK_OFFSET, 4) !=
            ((IOPMP_MD_NUM_MAX << 1) | 1));
    val_u32 = IOPMP_ENTRY_NUM_MAX;
    FAIL_IF(iopmp_lock_entries(&iopmp, &val_u32, true) != IOPMP_OK);
    FAIL_IF(read_register(&iopmp_dev, ENTRYLCK_OFFSET, 4) !=
            ((IOPMP_ENTRY_NUM_MAX << 1) | 1));
    cfg.md_num = CFG_MD_NUM;
    END_TEST();

    START_TEST("Initialize with a model no compiled-in driver claims");
    reset_iopmp(&iopmp_dev, &cfg);
    /* No entry of iopmp_drivers[] claims a reserved SRCMD_FMT */
    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_RESERVED, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_ERR_NOT_SUPPORTED);
    END_TEST();

    START_TEST("Initialize with a model this instance does not report");
    reset_iopmp(&iopmp_dev, &cfg);
    /* The isolation driver is compiled in and claims SRCMD_FMT=1/MDCFG_FMT=0,
     * but this instance reports the Full Model in HWCFG3, so its
     * iopmp_drv_init_common() must reject the mismatch */
    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_1, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_ERR_NOT_SUPPORTED);
    END_TEST();

    START_TEST("A generic override applies to one instance, not the others");
    {
        IOPMP_t iopmp_ovr;

        /* Two instances in one image: one with an override, one without */
        FAIL_IF(libiopmp_setup(&iopmp_ovr, &cfg) != IOPMP_OK);
        iopmp_ovr.ops_override = &fake_ops_override;
        FAIL_IF(libiopmp_setup(&iopmp, &cfg) != IOPMP_OK);

        /* Member filled in: the override runs and ERR_CFG.ie stays clear */
        fake_set_global_intr_hits = 0;
        FAIL_IF(iopmp_set_global_intr(&iopmp_ovr, true) != IOPMP_OK);
        FAIL_IF(fake_set_global_intr_hits != 1);
        FAIL_IF(read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x2);

        /* ops_generic is NULL here, so the built-in runs and sets ERR_CFG.ie */
        FAIL_IF(iopmp_set_global_intr(&iopmp, true) != IOPMP_OK);
        FAIL_IF(fake_set_global_intr_hits != 1);
        FAIL_IF(!(read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x2));

        /* Member left NULL: the override instance falls back to the built-in */
        iopmp_lock_err_cfg(&iopmp_ovr);
        FAIL_IF(!(read_register(&iopmp_dev, ERR_CFG_OFFSET, 4) & 0x1));
    }
    END_TEST();

    START_TEST("capture_error dispatches an invalidate_error override");
    {
        IOPMP_t iopmp_ovr;

        FAIL_IF(libiopmp_setup(&iopmp_ovr, &cfg) != IOPMP_OK);
        iopmp_ovr.ops_override = &fake_ops_override;
        /* RRID 2 is associated with a MD that owns no entry, so the access
         * below hits no rule and leaves a record behind */
        FAIL_IF(iopmp_set_rrid_md_association(&iopmp_ovr, 2, 0x8, 0, &val_u64,
                                              false) != IOPMP_OK);
        iopmp_set_enable(&iopmp_ovr);
        receiver_port(2, 364, 0, 0, READ_ACCESS, 0, &iopmp_trans_req);
        iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp,
                              &intrpt);
        FAIL_IF(iopmp_trans_rsp.status != IOPMP_ERROR);

        /* capture_error is the built-in here, but invalidate_error is not:
         * the built-in has to reach the override rather than clear the record
         * itself, so ERR_INFO.v survives */
        fake_invalidate_error_hits = 0;
        FAIL_IF(iopmp_capture_error(&iopmp_ovr, &err_report, true) != IOPMP_OK);
        FAIL_IF(fake_invalidate_error_hits != 1);
        FAIL_IF(!(read_register(&iopmp_dev, ERR_INFO_OFFSET, 4) & 0x1));
    }
    END_TEST();

    START_TEST("Stall and resume dispatch the overrides they rely on");
    {
        struct iopmp_operations_override ops = {
            .poll_mdstall = fake_poll_mdstall,
        };
        IOPMP_t iopmp_ovr;

        FAIL_IF(libiopmp_setup(&iopmp_ovr, &cfg) != IOPMP_OK);
        iopmp_ovr.ops_override = &ops;
        val_u64 = 0x8;
        FAIL_IF(iopmp_stall_transactions_by_mds(&iopmp_ovr, &val_u64, false,
                                                true) != IOPMP_OK);
        FAIL_IF(fake_poll_mdstall_hits[1] != 1);
        FAIL_IF(iopmp_resume_transactions(&iopmp_ovr, true) != IOPMP_OK);
        FAIL_IF(fake_poll_mdstall_hits[0] != 1);

        /* MDSTALL.md cannot select MD(3), so the built-in undoes the stall */
        ops.resume_transactions = fake_resume_transactions;
        hardwire_addr = MDSTALL_OFFSET;
        hardwire_zero_bits = 0x8 << 1;
        ret = iopmp_stall_transactions_by_mds(&iopmp_ovr, &val_u64, false,
                                              false);
        hardwire_addr = UINTPTR_MAX;
        FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
        FAIL_IF(fake_resume_transactions_hits != 1);
    }
    END_TEST();

    START_TEST("Resume again after the stall of a probe is not undone");
    {
        const struct iopmp_operations_override ops = {
            .resume_transactions = fake_failed_resume,
        };
        IOPMP_t iopmp_ovr;

        /* MDSTALL.md can select every MD, then every MD but MD(3) */
        for (int i = 0; i < 2; i++) {
            FAIL_IF(libiopmp_setup(&iopmp_ovr, &cfg) != IOPMP_OK);
            iopmp_ovr.ops_override = &ops;
            hardwire_addr = (i == 0) ? UINTPTR_MAX : MDSTALL_OFFSET;
            hardwire_zero_bits = 0x8 << 1;
            ret = iopmp_probe_stall_by_md(&iopmp_ovr, &val_u64);
            hardwire_addr = UINTPTR_MAX;
            FAIL_IF(ret != IOPMP_ERR_ILLEGAL_VALUE);
            /* The built-in resume works */
            iopmp_ovr.ops_override = NULL;
            FAIL_IF(iopmp_resume_transactions(&iopmp_ovr, true) != IOPMP_OK);
            FAIL_IF(read_register(&iopmp_dev, MDSTALL_OFFSET, 4) != 0);
        }
    }
    END_TEST();
#endif

    free(memory);

#if (SRC_ENFORCEMENT_EN)
    START_TEST("Test SourceEnforcement Enable Feature");
    reset_iopmp(&iopmp_dev, &cfg);

    ret = iopmp_init(&iopmp, 0, IOPMP_SRCMD_FMT_0, IOPMP_MDCFG_FMT_0,
                     IOPMP_IMPID_NOT_SPECIFIED);
    FAIL_IF(ret != IOPMP_OK);
    ret = iopmp_set_rrid_md_association(&iopmp, 0, 0x1, 0, &val_u64, false);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x1);
    ret = iopmp_sps_set_rrid_md_read(&iopmp, 0, 0x1, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x1);
    ret = iopmp_sps_set_rrid_md_write(&iopmp, 0, 0x1, 0, &val_u64);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u64 != 0x1);
    val_u32 = 2;
    ret = iopmp_set_md_entry_association(&iopmp, 0, &val_u32);
    FAIL_IF(ret != IOPMP_OK);
    FAIL_IF(val_u32 != 2);
    ret = iopmp_encode_entry(&iopmp, entries, 1, 360, 8,
                             IOPMP_ENTRY_W | IOPMP_ENTRY_R, 0, &num_encoded);
    FAIL_IF(ret != IOPMP_OK || num_encoded != 1);  // Single NAPOT entry
    FAIL_IF(entries[0].addr != (360 >> 2));
    FAIL_IF(entries[0].cfg != (IOPMP_ENTRY_A_NAPOT | IOPMP_ENTRY_W | IOPMP_ENTRY_R));
    ret = iopmp_set_entry(&iopmp, entries, 0);
    FAIL_IF(ret != IOPMP_OK);
    iopmp_set_enable(&iopmp);

    receiver_port(32, 360, 0, 3, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    receiver_port(12, 360, 0, 3, WRITE_ACCESS, 1, &iopmp_trans_req);
    // requestor Port Signals
    iopmp_validate_access(&iopmp_dev, &iopmp_trans_req, &iopmp_trans_rsp, &intrpt);
    CHECK_IOPMP_TRANS(&iopmp_dev, IOPMP_SUCCESS, ENTRY_MATCH);
    write_register(&iopmp_dev, ERR_INFO_OFFSET, 0, 4);
    END_TEST();
#endif

    return 0;
}
