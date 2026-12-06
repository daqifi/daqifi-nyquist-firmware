#!/usr/bin/env bash
# #1367: mutation proof for tests/host/test_1367_part_scan.c.
#
# Each mutant removes ONE refusal term (or one matching rule) from the REAL
# firmware/src/Util/SdPartScan.h, compiles test_1367_part_scan.c against the
# mutated copy, and requires the test to FAIL. A mutant whose pattern does not
# match exactly once is a harness error, never a pass: an edit that silently
# applies nowhere proves nothing.
#
# Usage: bash tests/host/mut1367_partscan.sh   (from anywhere; exit 0 = all killed)
set -u
here="$(cd "$(dirname "$0")" && pwd)"
util="$here/../../firmware/src/Util"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cc="${CC:-cc}"
cflags="-std=c11 -Wall -Wextra -O0"
pass=0; fail=0

mutant() {   # name, python-literal old, python-literal new
    local name="$1" old="$2" new="$3"
    mkdir -p "$work/$name"
    if ! python3 - "$util/SdPartScan.h" "$work/$name/SdPartScan.h" "$old" "$new" <<'PY'
import sys
src, dst, old, new = sys.argv[1:5]
s = open(src).read()
n = s.count(old)
if n != 1:
    print("pattern matched %d times" % n)
    sys.exit(2)
open(dst, "w").write(s.replace(old, new))
PY
    then
        echo "HARNESS ERROR  $name: pattern did not match exactly once"
        fail=$((fail+1)); return
    fi
    if ! $cc $cflags -I"$work/$name" -I"$util" -I"$here" -o "$work/$name/t" \
            "$here/test_1367_part_scan.c" 2>"$work/$name/cc.log"; then
        echo "HARNESS ERROR  $name: mutant does not compile"; sed -n 1,5p "$work/$name/cc.log"
        fail=$((fail+1)); return
    fi
    if "$work/$name/t" >/dev/null 2>&1; then
        echo "SURVIVED       $name"; fail=$((fail+1))
    else
        echo "killed         $name"; pass=$((pass+1))
    fi
}

# --- SdPartGuard_Check: each refusal term on its own ---------------------------
mutant guard_i_dropped \
'    SdPartGuard g = SdPartGuard_Ask(scratch, stat, ctx);         /* (i) */' \
'    SdPartGuard g = SDPARTGUARD_ALLOW;         /* (i) */'
mutant guard_i_fault_ignored \
'    if (g != SDPARTGUARD_ALLOW) {
        return g;
    }
    /* (ii) only outside' \
'    if (g == SDPARTGUARD_FOREIGN) {
        return g;
    }
    /* (ii) only outside'
# audit r6: every path the guard asks goes through SdPartGuard_Ask
mutant ask_file_allows \
'        case SDPARTGUARD_ENTRY_FILE:
            return SDPARTGUARD_FOREIGN;' \
'        case SDPARTGUARD_ENTRY_FILE:
            return SDPARTGUARD_ALLOW;'
mutant ask_dir_is_a_manifest \
'        case SDPARTGUARD_ENTRY_ABSENT:
        case SDPARTGUARD_ENTRY_DIR:
            return SDPARTGUARD_ALLOW;' \
'        case SDPARTGUARD_ENTRY_DIR:
            return SDPARTGUARD_FOREIGN;
        case SDPARTGUARD_ENTRY_ABSENT:
            return SDPARTGUARD_ALLOW;'
mutant ask_fault_allows \
'        case SDPARTGUARD_ENTRY_FAULT:
        default:
            return SDPARTGUARD_FAULT;' \
'        case SDPARTGUARD_ENTRY_FAULT:
        default:
            return SDPARTGUARD_ALLOW;'
mutant guard_ii_asked_in_configured_dir \
'    if (tDirLen == dirLen && SdPartScan_EqFold(target, configuredDir, dirLen)) {' \
'    if (0) {'
mutant guard_configured_dir_case_sensitive \
'    if (tDirLen == dirLen && SdPartScan_EqFold(target, configuredDir, dirLen)) {' \
'    if (tDirLen == dirLen && memcmp(target, configuredDir, dirLen) == 0) {'
mutant guard_ii_dropped \
'    return SdPartGuard_Ask(scratch, stat, ctx);                  /* (ii) */' \
'    return SDPARTGUARD_ALLOW;                  /* (ii) */'
mutant guard_unformable_path_allows \
'    if (slash == NULL) {
        return SDPARTGUARD_FAULT;      /* generateFilename always joins a dir */' \
'    if (slash == NULL) {
        return SDPARTGUARD_ALLOW;      /* generateFilename always joins a dir */'
# audit r3: (ii) asks for the OWNER of the leaf, not the configured name
mutant guard_ii_owner_is_the_configured_name \
'                 (int)tDirLen, target, (int)(dash - leaf), leaf,
                 (extAt != NULL) ? extAt : "");' \
'                 (int)tDirLen, target, (int)strlen(file), file, "");'
mutant guard_ii_split_at_the_first_dash \
'        if (*q == '"'"'-'"'"') {
            dash = q;
        }' \
'        if (*q == '"'"'-'"'"' && dash == NULL) {
            dash = q;
        }'
mutant guard_ii_accepts_any_index \
'    if (dash == NULL || (dash + 1) >= stemEnd
            || SdManifest_ParsePartIndexDigits(dash + 1, stemEnd) == SDMANIFEST_PART_NONE) {' \
'    if (dash == NULL || (dash + 1) >= stemEnd) {'
mutant guard_ii_skipped \
'    if (dash == NULL || (dash + 1) >= stemEnd
            || SdManifest_ParsePartIndexDigits(dash + 1, stemEnd) == SDMANIFEST_PART_NONE) {' \
'    if (1) {'
mutant guard_ii_extension_dropped \
'                 (extAt != NULL) ? extAt : "");' \
'                 "");'

# --- SdPartScan_DirFinish: each ",1" START term on its own ---------------------
mutant dir_ii_dropped \
'    if (d->sawBaseManifest && d->sawBasePart) {' \
'    if (0) {'
mutant dir_ii_bucket_condition_dropped \
'    } else if (kind == SDPARTSCAN_BASE_MANIFEST && d->inBucket) {' \
'    } else if (kind == SDPARTSCAN_BASE_MANIFEST) {'
mutant dir_i_present_ignored \
'        const SdDefName_Stat s = stat(scratch, ctx);
        if (s == SDDEFNAME_STAT_PRESENT) {
            return SDPARTSCAN_DIR_FOREIGN;
        }' \
'        const SdDefName_Stat s = stat(scratch, ctx);
        if (0) {
            return SDPARTSCAN_DIR_FOREIGN;
        }'
mutant dir_i_fault_ignored \
'        if (s != SDDEFNAME_STAT_ABSENT) {
            return SDPARTSCAN_DIR_FAULT;
        }
    }' \
'        if (0) {
            return SDPARTSCAN_DIR_FAULT;
        }
    }'
# audit r4: past capacity the START pass leaves the rest to the open-time check
mutant dir_past_capacity_faults \
'            return SDPARTSCAN_DIR_FAULT;
        }
    }
    return SDPARTSCAN_DIR_CLEAR;
}' \
'            return SDPARTSCAN_DIR_FAULT;
        }
    }
    return (d->nPending == SDPARTSCAN_PENDING_MAX) ? SDPARTSCAN_DIR_FAULT : SDPARTSCAN_DIR_CLEAR;
}'
mutant dir_capacity_one_short \
'        if (d->nPending < SDPARTSCAN_PENDING_MAX) {
            d->pending[d->nPending++] = part;
        }' \
'        if (d->nPending + 1u < SDPARTSCAN_PENDING_MAX) {
            d->pending[d->nPending++] = part;
        }'
mutant dir_finish_ignores_grant \
'    if (!q->granted) {
        return SDPARTSCAN_DIR_CLEAR;
    }
    if (d->sawBaseManifest' \
'    if (0) {
        return SDPARTSCAN_DIR_CLEAR;
    }
    if (d->sawBaseManifest'

# --- the scan's matching rules and the mask -----------------------------------
mutant classify_case_sensitive \
'        if (SdManifest_FoldChar(s[i]) != SdManifest_FoldChar(t[i])) {' \
'        if (s[i] != t[i]) {'
mutant classify_accepts_padded_index \
'        const uint32_t part = SdManifest_ParsePartIndexDigits(p + 1, extAt);' \
'        const uint32_t part = (uint32_t)(extAt - (p + 1));'
mutant classify_accepts_000 \
'        if (cand == 0u) {
            return SDPARTSCAN_NONE;
        }' \
'        if (0) {
            return SDPARTSCAN_NONE;
        }'
mutant fold_ignores_part_manifests \
'    if (kind == SDPARTSCAN_PART_DATA || kind == SDPARTSCAN_PART_MANIFEST) {' \
'    if (kind == SDPARTSCAN_PART_DATA) {'
mutant fold_ignores_base_data \
'    } else if (kind == SDPARTSCAN_BASE_DATA
               || (kind == SDPARTSCAN_BASE_MANIFEST && !inBucket)) {' \
'    } else if ((kind == SDPARTSCAN_BASE_MANIFEST && !inBucket)) {'
mutant fold_ignores_base_manifest \
'    } else if (kind == SDPARTSCAN_BASE_DATA
               || (kind == SDPARTSCAN_BASE_MANIFEST && !inBucket)) {' \
'    } else if (kind == SDPARTSCAN_BASE_DATA) {'
mutant fold_base_manifest_in_a_bucket \
'               || (kind == SDPARTSCAN_BASE_MANIFEST && !inBucket)) {' \
'               || (kind == SDPARTSCAN_BASE_MANIFEST)) {'
mutant classify_base_data_as_none \
'        kind = isMfst ? SDPARTSCAN_BASE_MANIFEST : SDPARTSCAN_BASE_DATA;' \
'        kind = isMfst ? SDPARTSCAN_BASE_MANIFEST : SDPARTSCAN_NONE;'
mutant feed_skips_directories \
'        if (kind == SDPARTSCAN_BASE_DATA || kind == SDPARTSCAN_BASE_MANIFEST
                || kind == SDPARTSCAN_PART_DATA) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }' \
'        if (0) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }'
mutant feed_directory_is_a_part \
'        if (kind == SDPARTSCAN_BASE_DATA || kind == SDPARTSCAN_BASE_MANIFEST
                || kind == SDPARTSCAN_PART_DATA) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }' \
'        {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }'
# audit r5: a directory at a part DATA path takes that part
mutant feed_directory_never_a_part_path \
'        if (kind == SDPARTSCAN_BASE_DATA || kind == SDPARTSCAN_BASE_MANIFEST
                || kind == SDPARTSCAN_PART_DATA) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }
        return;' \
'        if (kind == SDPARTSCAN_BASE_DATA || kind == SDPARTSCAN_BASE_MANIFEST) {
            SdPartScan_Fold(&d->masks, kind, cand, d->inBucket);
        }
        return;'
mutant probe_ignores_mask \
'    if (k < SDPARTSCAN_MASK_BITS && ((c->taken >> k) & 1u) != 0u) {' \
'    if (0) {'
mutant probe_skips_rotation_part \
'    return SdDefName_Fold(SDDEFNAME_CAND_FREE,
                          c->checks->rotationPart(candidate, c->checks->ctx));' \
'    return SDDEFNAME_CAND_FREE;'
mutant probe_asks_the_full_check \
'    return SdDefName_Fold(SDDEFNAME_CAND_FREE,
                          c->checks->rotationPart(candidate, c->checks->ctx));' \
'    return SdDefName_CheckCandidate(candidate, c->checks);'

# --- (i) across directories and (iii): the bucket-placed first file ----------
mutant dir_home_hit_ignored \
'    if (d->homeHit) {
        return SDPARTSCAN_DIR_FOREIGN;
    }' \
'    if (0) {
        return SDPARTSCAN_DIR_FOREIGN;
    }'
mutant feed_home_never_matches \
'                if (d->home->idx[i] == part) {' \
'                if (0) {'
mutant home_from_carries_nothing \
'        h->idx[h->n++] = d->pending[i];' \
'        (void)0;'
mutant guard_iii_dropped \
'        g = SdPartGuard_Ask(scratch, stat, ctx);                 /* (iii) */' \
'        g = SDPARTGUARD_ALLOW;                 /* (iii) */'
mutant guard_iii_fault_ignored \
'        if (g != SDPARTGUARD_ALLOW) {
            return g;
        }' \
'        if (g == SDPARTGUARD_FOREIGN) {
            return g;
        }'
# audit r6: the START pass reads past a bucket gap, never past a missing configured dir
mutant pass_stops_at_a_gap \
'    return bucket != 0u;' \
'    return false;'
mutant pass_reads_past_a_missing_configured_dir \
'    return bucket != 0u;' \
'    return true;'
mutant guard_iii_own_name_not_skipped \
'    if (!(leafLen == strlen(file) && SdPartScan_EqFold(leaf, file, leafLen))) {' \
'    if (1) {'

# --- the mode ------------------------------------------------------------------
mutant mode_grant_walks \
'    if (overwriteGranted) {
        return SDNAME_MODE_GRANT_CHECK;
    }' \
'    if (0) {
        return SDNAME_MODE_GRANT_CHECK;
    }'

echo "---- $pass killed, $fail survived or harness errors"
[ "$fail" -eq 0 ]
