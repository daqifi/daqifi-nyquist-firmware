/* #1532: the list of folders a file change must search.
 *
 * The one dangerous error is a folder that is NOT listed although the card
 * would find one of the session's names in it, or the other way round, a folder
 * that is searched although main's search never gets there (section 6). For
 * the first, the judge here is the card
 * driver itself: the REAL ff.c, on a RAM disk, answers f_stat for every name a
 * session can ask for, and every hit must be in a listed folder. The entries
 * are fed to the REAL SdPartScan_DirFeed the way sd_PartScanDir feeds them
 * (long name, then the 8.3 name when it differs); that feeding is the only
 * thing copied here, and the recipe checks it against the source. */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include "SdPartScan.h"
#include "ff.h"
#include "diskio.h"
#include "test_framework.h"

#define MAXCAND 64u

/* ---- RAM disk ------------------------------------------------------------ */
#define SECTORS 32768u
static uint8_t disk[SECTORS * 512u];
static FATFS fs;
PARTITION VolToPart[FF_VOLUMES] = { { 0, 0 } };    /* physical drive 0, found automatically */
DSTATUS disk_initialize(uint8_t d) { (void)d; return 0; }
DSTATUS disk_status(uint8_t d) { (void)d; return 0; }
DRESULT disk_read(uint8_t d, uint8_t *b, uint32_t s, uint32_t n) {
    (void)d; memcpy(b, disk + (size_t)s * 512u, (size_t)n * 512u); return RES_OK;
}
DRESULT disk_write(uint8_t d, const uint8_t *b, uint32_t s, uint32_t n) {
    (void)d; memcpy(disk + (size_t)s * 512u, b, (size_t)n * 512u); return RES_OK;
}
DRESULT disk_ioctl(uint8_t d, uint8_t c, void *b) {
    (void)d;
    if (c == GET_SECTOR_COUNT) { uint32_t v = SECTORS; memcpy(b, &v, 4); }
    if (c == GET_BLOCK_SIZE) { uint32_t v = 1u; memcpy(b, &v, 4); }
    if (c == GET_SECTOR_SIZE) { uint16_t v = 512u; memcpy(b, &v, 2); }
    return RES_OK;
}
DWORD get_fattime(void) { return 0x58000000u; }

static void card_format(void) {
    static uint8_t work[4096];
    memset(disk, 0, sizeof(disk));
    (void)f_mount(0, "", 0);
    if (f_mkfs("", 0, work, sizeof(work)) != FR_OK || f_mount(&fs, "", 1) != FR_OK) {
        printf("    RAM disk could not be formatted\n");
        exit(2);
    }
}
static void must(FRESULT r, const char *what) {
    if (r != FR_OK) { printf("    card setup failed: %s -> %d\n", what, (int)r); exit(2); }
}
static void touch(const char *p) {
    FIL f;
    must(f_open(&f, p, FA_WRITE | FA_CREATE_NEW), p);
    must(f_close(&f), p);
}
static bool card_finds(const char *p) {
    FILINFO i;
    const FRESULT r = f_stat(p, &i);
    if (r != FR_OK && r != FR_NO_FILE && r != FR_NO_PATH && r != FR_INVALID_NAME) {
        printf("    f_stat %s -> %d\n", p, (int)r); exit(2);
    }
    return r == FR_OK;
}

/* ---- the scan, over the real directory reader ---------------------------- */
static void split(const char *base, SdPartScan_Query *q) {
    const char *dot = strrchr(base, '.');
    memset(q, 0, sizeof(*q));
    q->stem = base;
    q->stemLen = (dot != NULL) ? (size_t)(dot - base) : strlen(base);
    q->ext = (dot != NULL) ? dot : "";
    q->maxCand = MAXCAND;
}
static bool looks_in(const SdNameFolders *l, const char *dir, const char *name,
                     uint32_t part, unsigned cur, unsigned folder) {
    return SdNameFolders_Ask(l, dir, name, part, cur, folder) == SDFOLDER_SEARCH;
}
static SdFolderBits scan_bits(const char *base) {
    SdPartScan_Query q;
    split(base, &q);
    SdFolderBits folders = { 0u, 0u };
    SdPartScan_Masks m = { 0u, 0u };
    for (unsigned b = 0u; b <= 64u; b++) {
        char dir[32];
        if (b == 0u) { strcpy(dir, "D"); } else { snprintf(dir, sizeof(dir), "D/P%03u", b); }
        DIR dh;
        if (f_opendir(&dh, dir) != FR_OK) { SdNameFolders_Note(&folders.missing, b); continue; }
        SdPartScan_Dir d;
        SdPartScan_DirBegin(&d, m, b != 0u);
        FILINFO st;
        while (f_readdir(&dh, &st) == FR_OK && st.fname[0] != '\0') {
            const bool isDir = (st.fattrib & AM_DIR) != 0;
            /* FEED-BEGIN (compared with sd_PartScanDir by the recipe) */
            SdPartScan_DirFeed(&d, &q, st.fname, isDir);
            st.altname[sizeof(st.altname) - 1u] = '\0';
            const size_t altLen = strlen(st.altname);
            if (altLen != 0u && (altLen != strlen(st.fname)
                                 || !SdPartScan_EqFold(st.altname, st.fname, altLen))) {
                SdPartScan_DirFeed(&d, &q, st.altname, isDir);
            }
            /* FEED-END */
        }
        (void)f_closedir(&dh);
        m = d.masks;
        if (d.nameHere) { SdNameFolders_Note(&folders.named, b); }
    }
    return folders;
}
static uint64_t scan(const char *base) { return scan_bits(base).named; }
static void set(SdNameFolders *l, const char *dir, const char *name, uint64_t named) {
    const SdFolderBits bits = { named, 0u };
    SdNameFolders_Set(l, dir, name, &bits);
}

/* "<stem>[_NNN]<ext>", the walk's candidate k, as a session name. */
static void cand_name(char *out, size_t n, const SdPartScan_Query *q, unsigned k) {
    if (k == 0u) { snprintf(out, n, "%.*s%s", (int)q->stemLen, q->stem, q->ext); }
    else { snprintf(out, n, "%.*s_%03u%s", (int)q->stemLen, q->stem, k, q->ext); }
}

/* For every candidate, part and folder: a hit by the card must be probed.
 * Returns how many hits the card reported. */
static unsigned hits, misses;
static void judge(const char *base, const uint32_t *parts, unsigned nParts) {
    SdPartScan_Query q;
    split(base, &q);
    const SdFolderBits folders = scan_bits(base);
    for (unsigned k = 0u; k < MAXCAND; k++) {
        char name[80];
        cand_name(name, sizeof(name), &q, k);
        if (strlen(name) >= SDNAMEFOLDERS_TEXT) { continue; }
        SdNameFolders l;
        SdNameFolders_Set(&l, "D", name, &folders);
        SdPartScan_Query s;
        split(name, &s);
        for (unsigned b = 1u; b <= 64u; b++) {
            char dir[16];
            snprintf(dir, sizeof(dir), "D/P%03u", b);
            if (!card_finds(dir)) { continue; }
            for (unsigned i = 0u; i < nParts; i++) {
                char path[128];
                snprintf(path, sizeof(path), "%s/%.*s-%u%s", dir, (int)s.stemLen, s.stem,
                         (unsigned)parts[i], s.ext);
                if (!card_finds(path)) { continue; }
                hits++;
                if (!looks_in(&l, "D", name, parts[i], 0u, b)) {
                    misses++;
                    printf("    the card finds '%s' and the list leaves it out\n", path);
                }
            }
        }
    }
}

static const uint32_t kParts[] = { 1u, 2u, 7u, 63u, 64u, 999u, 10063u };
#define NPARTS (sizeof(kParts) / sizeof(kParts[0]))

static void folders_upto(unsigned n) {
    card_format();
    must(f_mkdir("D"), "D");
    for (unsigned b = 1u; b <= n; b++) {
        char p[16];
        snprintf(p, sizeof(p), "D/P%03u", b);
        must(f_mkdir(p), p);
    }
}

/* ---- 1. whatever the card finds is listed --------------------------------- */
TEST(every_name_the_card_finds_is_in_a_listed_folder) {
    static const char *const bases[] = {
        "exp.csv", "EXP.CSV", "Exp.Csv", "noext", "a.b.csv", "my log.csv", "x-1.csv",
        "long recording name 2026.csv", "default.bin", "a_001.csv", "[b]+c=d,e.csv", "data~1.csv",
    };
    for (unsigned i = 0u; i < sizeof(bases) / sizeof(bases[0]); i++) {
        folders_upto(12u);
        SdPartScan_Query q;
        split(bases[i], &q);
        for (unsigned b = 1u; b <= NPARTS; b++) {
            char p[128];
            const unsigned k = (b * 9u) % MAXCAND;
            char name[80];
            cand_name(name, sizeof(name), &q, (b & 1u) ? 0u : k);
            SdPartScan_Query s;
            split(name, &s);
            snprintf(p, sizeof(p), "D/P%03u/%.*s-%u%s", b, (int)s.stemLen, s.stem,
                     (unsigned)kParts[b - 1u], s.ext);
            for (char *c = strrchr(p, '/'); *c != '\0'; c++) {       /* other case */
                if ((b % 3u) == 0u && *c >= 'a' && *c <= 'z') { *c = (char)(*c - 'a' + 'A'); }
            }
            if ((b % 4u) == 0u) { must(f_mkdir(p), p); } else { touch(p); }
        }
        const unsigned before = hits;
        judge(bases[i], kParts, NPARTS);
        ASSERT_TRUE(hits - before >= NPARTS);      /* the judge really found them */
    }
    ASSERT_EQ(misses, 0);
}

/* ---- 2. an 8.3 name another system gave a long name ------------------------ */
/* Linux vfat can store "holiday pictures.csv" with the 8.3 name "EXP-1.CSV"
 * and no '~'. FatFs finds that file under "exp-1.csv". */
static void patch_short_name(const char *oldName11, const char *newName11) {
    for (size_t o = 0; o + 32u <= sizeof(disk); o += 32u) {
        if (memcmp(disk + o, oldName11, 11) != 0 || disk[o + 11] == 0x0F) { continue; }
        memcpy(disk + o, newName11, 11);
        uint8_t sum = 0u;
        for (int i = 0; i < 11; i++) {
            sum = (uint8_t)(((sum & 1u) << 7) + (sum >> 1) + (uint8_t)newName11[i]);
        }
        for (size_t l = o - 32u; disk[l + 11] == 0x0F; l -= 32u) {
            disk[l + 13] = sum;
            if ((disk[l] & 0x40u) != 0u) { break; }
        }
        (void)f_mount(0, "", 0);
        must(f_mount(&fs, "", 1), "remount");
        return;
    }
    printf("    short name not found on the card\n");
    exit(2);
}
TEST(a_short_name_without_a_tilde_is_listed_too) {
    folders_upto(5u);
    touch("D/P004/holiday pictures.csv");
    patch_short_name("HOLIDA~1CSV", "EXP-1   CSV");
    ASSERT_TRUE(card_finds("D/P004/holiday pictures.csv"));
    ASSERT_TRUE(card_finds("D/P004/exp-1.csv"));
    const unsigned before = hits;
    judge("exp.csv", kParts, NPARTS);
    ASSERT_TRUE(hits > before);
    ASSERT_EQ(misses, 0);
    ASSERT_EQ(scan("exp.csv"), 1u << 3);
}

/* ---- 3. what the list is for: emptied and unrelated folders drop out ------- */
TEST(emptied_and_unrelated_folders_are_skipped) {
    folders_upto(20u);
    for (unsigned b = 1u; b <= 20u; b++) {
        for (unsigned n = 0u; n < 64u; n++) {
            char p[64];
            snprintf(p, sizeof(p), "D/P%03u/exp-%u.csv", b, b * 64u + n);
            touch(p);
            if (b != 7u || n != 5u) { must(f_unlink(p), p); }
        }
        char u[64];
        snprintf(u, sizeof(u), "D/P%03u/other-%u.csv", b, b);
        touch(u);
    }
    ASSERT_EQ(scan("exp.csv"), 1u << 6);
    SdNameFolders l;
    set(&l, "D", "exp.csv", scan("exp.csv"));
    unsigned visited = 0u;
    for (unsigned b = 0u; b <= 64u; b++) {
        visited += looks_in(&l, "D", "exp.csv", 3u, 0u, b) ? 1u : 0u;
    }
    ASSERT_EQ(visited, 2);      /* the current folder and P007 */
}

/* ---- 4. a file of any kind, in any candidate's name, lists its folder ------- */
TEST(every_kind_of_entry_lists_its_folder_and_no_other_does) {
    folders_upto(9u);
    touch("D/P001/exp-3.csv");
    touch("D/P002/exp-3.csv.mfst");
    touch("D/P003/exp.csv");
    touch("D/P004/exp_063.csv.mfst");
    must(f_mkdir("D/P005/exp_002-9.csv"), "dir");
    touch("D/P006/exp-03.csv");        /* not a name a session writes */
    touch("D/P007/exp_064.csv");       /* past the last candidate */
    touch("D/P008/expo-1.csv");
    touch("D/exp-1.csv");              /* the configured directory has no bit */
    ASSERT_EQ(scan("exp.csv"), 0x1Fu);
}

/* ---- 5. when the list does not apply, everything is searched ---------------- */
static unsigned searched(const SdNameFolders *l, const char *dir, const char *name,
                         uint32_t part, unsigned cur) {
    unsigned n = 0u;
    for (unsigned b = cur; b <= 64u; b++) {
        n += looks_in(l, dir, name, part, cur, b) ? 1u : 0u;
    }
    return n;
}
TEST(an_old_list_never_serves_a_new_session) {
    SdNameFolders l;
    memset(&l, 0xA5, sizeof(l));
    set(&l, "D", "old.csv", 0u);
    ASSERT_EQ(searched(&l, "D", "old.csv", 1u, 0u), 1);
    ASSERT_EQ(searched(&l, "D", "new.csv", 1u, 0u), 65);        /* other name */
    ASSERT_EQ(searched(&l, "D2", "old.csv", 1u, 0u), 65);       /* other directory */
    ASSERT_EQ(searched(&l, "D", "old.cs", 1u, 0u), 65);
    ASSERT_EQ(searched(&l, NULL, "old.csv", 1u, 0u), 65);
    ASSERT_EQ(searched(&l, "D", NULL, 1u, 0u), 65);
    SdNameFolders_Clear(&l);                                    /* next arm, or unmount */
    ASSERT_EQ(searched(&l, "D", "old.csv", 1u, 0u), 65);
    ASSERT_EQ(searched(&l, "", "", 1u, 0u), 65);                /* empty matches empty */
}
TEST(a_set_that_fails_leaves_no_list_behind) {
    SdNameFolders l;
    set(&l, "D", "exp.csv", 0u);
    ASSERT_TRUE(l.valid);
    set(&l, "D", "data~1.csv", 0u);
    ASSERT_FALSE(l.valid);
    ASSERT_EQ(searched(&l, "D", "exp.csv", 1u, 0u), 65);
}
TEST(the_first_open_searches_everything) {
    SdNameFolders l;
    set(&l, "D", "exp.csv", 0u);
    ASSERT_EQ(searched(&l, "D", "exp.csv", 0u, 0u), 65);
}
TEST(the_current_folder_is_always_searched) {
    SdNameFolders l;
    set(&l, "D", "exp.csv", 0u);
    for (unsigned cur = 0u; cur <= 64u; cur++) {
        ASSERT_TRUE(looks_in(&l, "D", "exp.csv", 5u, cur, cur));
        ASSERT_EQ(searched(&l, "D", "exp.csv", 5u, cur), 1);
    }
}
TEST(every_folder_has_its_own_bit) {
    for (unsigned b = 1u; b <= 64u; b++) {
        uint64_t f = 0u;
        SdNameFolders_Note(&f, b);
        SdNameFolders l;
        set(&l, "D", "exp.csv", f);
        for (unsigned p = 1u; p <= 64u; p++) {
            ASSERT_EQ(looks_in(&l, "D", "exp.csv", 1u, 0u, p), p == b);
        }
    }
    uint64_t f = 0u;
    SdNameFolders_Note(&f, 0u);
    SdNameFolders_Note(&f, 65u);
    ASSERT_TRUE(f == 0u);
}
/* Names the card stores or finds differently from how the scan compares them. */
TEST(a_name_the_card_reads_differently_gets_no_list) {
    static const char *const no[] = { "", "sub/exp.csv", "data~1.csv", "exp.csv ", "exp.csv.",
                                      "exp.", "\x82xp.csv", "e\x7Fp.csv" };
    for (unsigned i = 0u; i < sizeof(no) / sizeof(no[0]); i++) {
        SdNameFolders l;
        set(&l, "D", no[i], 0u);
        ASSERT_FALSE(l.valid);
    }
    ASSERT_FALSE(SdNameFolders_NameIsPlain(NULL));
    /* Why the trailing dot matters: the card stores another name. */
    folders_upto(1u);
    touch("D/P001/exp-1.");
    ASSERT_TRUE(card_finds("D/P001/exp-1"));
    SdNameFolders l;
    char longest[42];
    memset(longest, 'a', sizeof(longest));
    longest[41] = '\0';
    set(&l, "D", longest, 0u);      /* 41: longer than the field */
    ASSERT_FALSE(l.valid);
    set(&l, longest, "exp.csv", 0u);
    ASSERT_FALSE(l.valid);
    longest[40] = '\0';
    set(&l, longest, longest, 0u);
    ASSERT_TRUE(l.valid);
    ASSERT_EQ(searched(&l, longest, longest, 1u, 0u), 1);
}

/* ---- 6. the search gives main's answer, gaps included ----------------------- */
/* Main's search ends at the first folder that does not exist. Folders deleted
 * on a PC leave gaps, and a list that steps over one reaches a folder main
 * never would: the recording moved there and stopped when that was the last
 * one and full (#1538 review r2).
 *
 * So both searches run on the same model card, for EVERY combination of these
 * folder states over six folders and the configured directory, from every
 * current folder, for four file changes in a row, so folders the recording
 * creates itself are covered as well. A folder is full with two files here. */
#define GF 6u                           /* numbered folders; past the last: refused */
#define GFULL 2u
typedef enum { G_MISSING = 0, G_EMPTY, G_FULL, G_PART1, G_PART1_FULL, G_PART2, G_STATES } GState;
typedef struct { bool there[GF + 1u]; unsigned files[GF + 1u]; uint32_t parts[GF + 1u]; } GCard;

static void g_put(GCard *c, unsigned f, GState s) {
    c->there[f] = (s != G_MISSING);
    c->files[f] = (s == G_FULL || s == G_PART1_FULL) ? 2u
                : (s == G_PART1 || s == G_PART2) ? 1u : 0u;
    c->parts[f] = (s == G_PART1 || s == G_PART1_FULL) ? 2u : (s == G_PART2) ? 4u : 0u;
}
/* One file change, in the order of the open step. `l` NULL: main's search.
 * Returns the folder the part goes to, or -1 when the recording is refused. */
static int g_change(GCard *c, unsigned *cur, uint32_t part, const SdNameFolders *l) {
    bool reopen = false;
    for (unsigned probe = *cur; probe <= GF; probe++) {
        if (l != NULL) {
            const SdFolderAsk ask = SdNameFolders_Ask(l, "D", "exp.csv", part, *cur, probe);
            if (ask == SDFOLDER_END) { break; }
            if (ask == SDFOLDER_SKIP) { continue; }
        }
        if (probe != *cur && !c->there[probe]) { break; }
        if ((c->parts[probe] & (1u << part)) != 0u) { reopen = true; *cur = probe; break; }
    }
    while (!reopen && c->files[*cur] >= GFULL) {
        if (*cur >= GF) { return -1; }
        (*cur)++;
        c->there[*cur] = true;
    }
    if (!reopen) { c->files[*cur]++; c->parts[*cur] |= 1u << part; }
    return (int)*cur;
}
static void g_list(SdNameFolders *l, const GCard *c) {
    SdFolderBits bits = { 0u, 0u };
    for (unsigned f = 1u; f <= SDNAMEFOLDERS_MAX; f++) {
        if (f > GF || !c->there[f]) { SdNameFolders_Note(&bits.missing, f); }
        else if (c->parts[f] != 0u) { SdNameFolders_Note(&bits.named, f); }
    }
    SdNameFolders_Set(l, "D", "exp.csv", &bits);
}
TEST(every_layout_of_six_folders_gets_mains_answer) {
    unsigned long runs = 0u, differ = 0u, refused = 0u, gaps = 0u;
    for (unsigned layout = 0u; layout < 46656u * 3u; layout++) {   /* 6^6, and the directory */
        GCard card;
        static const GState home[3] = { G_EMPTY, G_FULL, G_PART1 };
        g_put(&card, 0u, home[layout / 46656u]);
        unsigned r = layout % 46656u;
        bool gap = false;
        for (unsigned f = 1u; f <= GF; f++) {
            g_put(&card, f, (GState)(r % G_STATES));
            r /= G_STATES;
            gap = gap || (f > 1u && card.there[f] && !card.there[f - 1u]);
        }
        SdNameFolders l;
        g_list(&l, &card);
        for (unsigned from = 0u; from <= GF; from++) {
            if (!card.there[from]) { continue; }
            GCard a = card, b = card;
            unsigned curA = from, curB = from;
            /* from 0: the session's first open comes first, as in a recording */
            for (uint32_t part = (from == 0u) ? 0u : 1u; part <= 4u; part++) {
                const int m = g_change(&a, &curA, part, NULL);
                const int n = g_change(&b, &curB, part, &l);
                if (m != n) {
                    if (differ++ == 0u) {
                        printf("    layout %u from %u part %u: main %d, with the list %d\n",
                               layout, from, (unsigned)part, m, n);
                    }
                    break;
                }
                if (m < 0) { refused++; break; }
            }
            runs++;
            gaps += gap ? 1u : 0u;
        }
    }
    printf("  searches compared with main: %lu recordings, %lu with a gap, %lu refused\n",
           runs, gaps, refused);
    ASSERT_EQ(differ, 0);
    ASSERT_TRUE(runs > 400000u && gaps > 100000u && refused > 1000u);
}
/* The reviewer's card, with the real reader: only P064 exists, full, and it
 * holds an old part 1. Main ends at P001, so the part goes to the directory. */
TEST(a_gap_ends_the_search_on_the_real_card) {
    card_format();
    must(f_mkdir("D"), "D");
    must(f_mkdir("D/P064"), "D/P064");
    touch("D/P064/exp-1.csv");
    const SdFolderBits bits = scan_bits("exp.csv");
    ASSERT_TRUE(bits.named == ((uint64_t)1u << 63));
    ASSERT_TRUE(bits.missing == UINT64_MAX >> 1);
    SdNameFolders l;
    SdNameFolders_Set(&l, "D", "exp.csv", &bits);
    ASSERT_EQ(SdNameFolders_Ask(&l, "D", "exp.csv", 1u, 0u, 0u), SDFOLDER_SEARCH);
    ASSERT_EQ(SdNameFolders_Ask(&l, "D", "exp.csv", 1u, 0u, 1u), SDFOLDER_END);
    ASSERT_EQ(SdNameFolders_Ask(&l, "D", "exp.csv", 1u, 63u, 64u), SDFOLDER_SEARCH);
    ASSERT_EQ(SdNameFolders_Ask(&l, "D", "exp.csv", 0u, 0u, 1u), SDFOLDER_SEARCH);
}

int main(void) {
    RUN(every_name_the_card_finds_is_in_a_listed_folder);
    RUN(a_short_name_without_a_tilde_is_listed_too);
    RUN(emptied_and_unrelated_folders_are_skipped);
    RUN(every_kind_of_entry_lists_its_folder_and_no_other_does);
    RUN(an_old_list_never_serves_a_new_session);
    RUN(a_set_that_fails_leaves_no_list_behind);
    RUN(the_first_open_searches_everything);
    RUN(the_current_folder_is_always_searched);
    RUN(every_folder_has_its_own_bit);
    RUN(a_name_the_card_reads_differently_gets_no_list);
    RUN(every_layout_of_six_folders_gets_mains_answer);
    RUN(a_gap_ends_the_search_on_the_real_card);
    printf("  names the card found: %u, left out by the list: %u\n", hits, misses);
    return TEST_SUMMARY();
}
