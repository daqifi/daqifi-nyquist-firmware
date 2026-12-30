#!/usr/bin/env python3
"""#1651: a pool-exhausted tick must still start its conversion.

The streaming deferred task starts the next conversion of every
software-triggered module (the AD7609 on NQ2/NQ3) in the trigger block at the
end of each loop iteration, after the pool_done label. When the sample pool was
exhausted the iteration used to `continue` past that block, so nothing
converted during the stall, and the first sample after it carried the reading
from before the stall under a fresh timestamp.

streaming.c is not host-compilable, so this reads the deferred task's loop and
checks the control flow the fix depends on:

  1. nothing in the loop body leaves the iteration early: no `continue`,
     `break` or `return` whose target is the outer loop;
  2. every `goto` in it targets pool_done, which appears once;
  3. between pool_done and the trigger block there is no control flow;
  4. the trigger block does not test the drop;
  5. the pool-exhausted branch ends with `goto pool_done`, and does not
     advance the test-pattern counter (the tail does, once per tick);
  6. the encoder wake appears once in the loop, at the loop body's own
     level, so every tick wakes the encoder, a dropped one included (#1570
     audit: an encoder that left a set queued must still be woken when every
     slot is queued, or the session stalls with no data and no error).

Usage:  check_1651_dropped_tick_triggers.py <streaming.c>
        check_1651_dropped_tick_triggers.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_main

FUNC_START = 'void _Streaming_Deferred_Interrupt_Task(void) {'
TRIGGER_IF = 'if (gBenchmarkMode != BENCHMARK_PIPELINE) {'
NULL_IF = re.compile(r'if\s*\(\s*pPublicSampleList\s*==\s*NULL\s*\)\s*\{')
NOTIFY = 'xTaskNotifyGive(gStreamingTaskHandle);'


def strip_c(text):
    """Blank out comments and string/char literals, keeping offsets."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == '\\' else 1
            j = min(j + 1, n)
            out.append(c + ' ' * (j - i - 2) + c)
            i = j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def match_brace(s, open_at):
    """Index of the '}' closing the '{' at open_at."""
    depth = 0
    for k in range(open_at, len(s)):
        if s[k] == '{':
            depth += 1
        elif s[k] == '}':
            depth -= 1
            if depth == 0:
                return k
    return -1


def match_paren(s, open_at):
    depth = 0
    for k in range(open_at, len(s)):
        if s[k] == '(':
            depth += 1
        elif s[k] == ')':
            depth -= 1
            if depth == 0:
                return k
    return -1


def loop_scopes(body):
    """(start, end, kind) of every loop or switch body nested in `body`.

    kind is 'loop' or 'switch'. A braceless body runs to its first ';'."""
    scopes = []
    for m in re.finditer(r'\b(for|while|switch|do)\b', body):
        kw = m.group(1)
        k = m.end()
        if kw != 'do':
            p = body.find('(', k)
            if p < 0 or body[k:p].strip():
                continue
            k = match_paren(body, p) + 1
            if k <= 0:
                continue
        rest = body[k:]
        lead = len(rest) - len(rest.lstrip())
        k += lead
        if kw == 'while' and body[k:k + 1] == ';':
            continue                      # the tail of a do-while
        if body[k:k + 1] == '{':
            end = match_brace(body, k)
        else:
            end = body.find(';', k)
        if end > k:
            scopes.append((k, end, 'switch' if kw == 'switch' else 'loop'))
    return scopes


def escapes(body):
    """Statements in `body` that leave the enclosing (outer) loop's iteration."""
    scopes = loop_scopes(body)
    found = []
    for m in re.finditer(r'\b(continue|break|return)\b', body):
        word, at = m.group(1), m.start()
        if word == 'return':
            found.append('return')
            continue
        kinds = ('loop',) if word == 'continue' else ('loop', 'switch')
        if not any(s < at < e and kind in kinds for s, e, kind in scopes):
            found.append(word)
    return found


def check(src):
    """'' when the control flow holds, else what went wrong."""
    src = strip_c(src.replace('\r\n', '\n'))
    if src.count(FUNC_START) != 1:
        return 'the deferred task found %d times, not once' % src.count(FUNC_START)
    f = src.index(FUNC_START) + len(FUNC_START) - 1
    fend = match_brace(src, f)
    func = src[f:fend + 1]
    w = re.search(r'while\s*\(\s*1\s*\)\s*\{', func)
    if not w:
        return 'the deferred task has no while (1) loop'
    lend = match_brace(func, w.end() - 1)
    loop = func[w.end():lend]

    bad = escapes(loop)
    if bad:
        return 'wrong behaviour: the loop body leaves the iteration early (%s), ' \
               'past the trigger block' % ', '.join(bad)

    targets = re.findall(r'\bgoto\s+(\w+)\s*;', loop)
    others = sorted(set(t for t in targets if t != 'pool_done'))
    if others:
        return 'wrong behaviour: a goto skips pool_done (%s)' % ', '.join(others)
    if len(re.findall(r'\bpool_done\s*:', loop)) != 1:
        return 'wrong behaviour: pool_done is not defined exactly once in the loop'

    label = re.search(r'\bpool_done\s*:', loop).end()
    if loop.count(TRIGGER_IF) != 1:
        return 'wrong behaviour: the trigger block is not found exactly once'
    trig = loop.index(TRIGGER_IF)
    if trig < label:
        return 'wrong behaviour: the trigger block comes before pool_done'
    gap = loop[label:trig]
    if re.search(r'\b(if|goto|continue|break|return|while|for|switch)\b|\?', gap):
        return 'wrong behaviour: control flow between pool_done and the trigger block'
    tbody_end = match_brace(loop, trig + len(TRIGGER_IF) - 1)
    tbody = loop[trig:tbody_end]
    if 'pPublicSampleList' in tbody:
        return 'wrong behaviour: the trigger block depends on the drop'

    nm = list(NULL_IF.finditer(loop))
    if len(nm) != 1:
        return 'wrong behaviour: the pool-exhausted branch is found %d times' % len(nm)
    nend = match_brace(loop, nm[0].end() - 1)
    nbody = loop[nm[0].end():nend]
    if not re.search(r'\bgoto\s+pool_done\s*;\s*$', nbody):
        return 'wrong behaviour: the pool-exhausted branch does not end at goto pool_done'
    if 'gTestPatternSampleCount' in nbody:
        return 'wrong behaviour: the pool-exhausted branch advances the test-pattern ' \
               'counter, and so does the tail'
    if len(re.findall(r'\bgTestPatternSampleCount\s*\+\+', loop)) != 1:
        return 'wrong behaviour: the test-pattern counter does not advance exactly ' \
               'once per iteration'

    if loop.count(NOTIFY) != 1:
        return 'wrong behaviour: the encoder wake is not found exactly once'
    at = loop.index(NOTIFY)
    if loop[:at].count('{') != loop[:at].count('}'):
        return 'wrong behaviour: the encoder wake is inside a block, so a tick ' \
               'can skip it'
    lead = loop[:at].rstrip()
    if not lead.endswith((';', '{', '}')) or re.search(r'\belse$', lead):
        return 'wrong behaviour: the encoder wake is the body of a condition, ' \
               'so a tick can skip it'
    return ''


# The branch marks its tick dropped (#1808) right before the goto; the
# mutants swap only the goto.
NULL_HEAD = ('                 * used to have room for one more set. */\n'
             '                tickDropped = true;\n')
NULL_TAIL = NULL_HEAD + '                goto pool_done;\n            }\n'
WAKE = '        ' + NOTIFY + '\n'

MUTANTS = (
    ('the old early continue', NULL_TAIL,
     NULL_HEAD + '                continue;\n            }\n'),
    ('the branch breaks out of the loop', NULL_TAIL,
     NULL_HEAD + '                break;\n            }\n'),
    ('the branch returns', NULL_TAIL,
     NULL_HEAD + '                return;\n            }\n'),
    ('the branch jumps past the trigger', NULL_TAIL,
     NULL_HEAD + '                goto trig_done;\n            }\n'),
    ('the trigger is gated on the drop', TRIGGER_IF,
     'if (gBenchmarkMode != BENCHMARK_PIPELINE && pPublicSampleList != NULL) {'),
    ('a skip between the label and the trigger',
     '            gDeferredTaskInCritical = 0;\n\n            // Pipeline mode',
     '            gDeferredTaskInCritical = 0;\n'
     '            if (pPublicSampleList == NULL) goto pool_done;\n'
     '\n            // Pipeline mode'),
    ('a dropped tick wakes no encoder (fw#1667 before the merge)', WAKE,
     '        if (pPublicSampleList != NULL) {\n    ' + WAKE + '        }\n'),
    ('the wake is the unbraced body of a condition', WAKE,
     '        if (pPublicSampleList != NULL)\n' + WAKE),
    ('the wake is the body of an else', WAKE,
     '        if (pPublicSampleList == NULL) { } else\n' + WAKE),
    ('there is no encoder wake', WAKE, ''),
    ('a dropped tick wakes the encoder twice', NULL_TAIL,
     NULL_HEAD + '                ' + NOTIFY + '\n                goto pool_done;\n'
     '            }\n'),
    ('the branch counts the test pattern too', NULL_TAIL,
     NULL_HEAD + '                gTestPatternSampleCount++;\n'
     '                goto pool_done;\n            }\n'),
    ('a continue inside a nested loop is still allowed (control: must PASS)',
     'zzz-never-present', ''),
)


def self_test(src, check, mutants):
    """Like the shared self-test, but a nested-loop continue must not trip it."""
    src = src.replace('\r\n', '\n')
    failed = []
    control = check(src)
    if control:
        failed.append('the unchanged source fails: ' + control)
    nested = src.replace(WAKE,
                         '        for (;;) { if (pendingTicks) continue; break; }\n'
                         + WAKE, 1)
    why = check(nested)
    if why:
        failed.append('a continue/break in a nested loop is flagged: ' + why)
    real = [m for m in mutants if m[1] != 'zzz-never-present']
    for name, old, new in real:
        if old not in src:
            failed.append('%s: nothing to change' % name)
            continue
        why = check(src.replace(old, new, 1))
        if not why.startswith('wrong behaviour'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, 1 nested-loop control, %d problems'
          % (len(real), len(failed)))
    return 1 if failed else 0


if __name__ == '__main__':
    argv = sys.argv[1:]
    if '--self-test' in argv:
        paths = [a for a in argv if a != '--self-test']
        if len(paths) != 1:
            print(__doc__)
            sys.exit(2)
        with open(paths[0], encoding='utf-8', newline='') as fh:
            sys.exit(self_test(fh.read(), check, MUTANTS))
    sys.exit(run_main(argv, __doc__, check, MUTANTS,
                      'ok: a pool-exhausted tick still reaches the trigger block, '
                      'and every tick wakes the encoder'))
