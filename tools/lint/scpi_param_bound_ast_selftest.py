#!/usr/bin/env python3
"""#1456: fixtures for scpi_param_bound_ast.py. Run through
`python3 tools/lint/scpi_param_bound_ast.py --self-test`.

Each construct an audit round of #1442 found the regex checker misreading is a
fixture here, and each must be caught by the GENERAL analysis: preprocess,
parse, bound. None has a rule of its own -- that is #1456's acceptance. Every
red fixture has a green twin that differs only in the property under test, so
a fixture cannot pass by failing for an unrelated reason.
"""
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import scpi_param_bound_ast as A  # noqa: E402

HEADER = r"""
#ifndef FIX_SCPI_H
#define FIX_SCPI_H
typedef struct _scpi_t scpi_t;
typedef int scpi_result_t;
typedef int scpi_bool_t;
typedef scpi_result_t (*scpi_command_callback_t)(scpi_t *);
typedef struct { const char *pattern; scpi_command_callback_t callback;
                 int tag; } scpi_command_t;
scpi_bool_t SCPI_Parameter(scpi_t *context, void *parameter, scpi_bool_t m);
#define NULL ((void *)0)
#endif
"""
GATE = r"""
#define SCPI_MAXP_SHIFT 8
#define SCPI_MAXP_FIELD ((int)0xF << SCPI_MAXP_SHIFT)
#define SCPI_MAXP_LIMIT 14
#define SCPI_MAXP(n) ((int)((n) + 1) << SCPI_MAXP_SHIFT)
#define SCPI_TAG_STREAM_OK 0x1
"""


def unit(body, rows):
    """A fixture SCPIInterface.c: `body` (callbacks and helpers), then the
    table from `rows` = [(pattern, callback, tag text or None)]."""
    lines = []
    for pat, cb, tag in rows:
        lines.append('    {.pattern = "%s", .callback = %s%s},'
                     % (pat, cb, ", .tag = %s" % tag if tag else ""))
    return ('#include "scpi.h"\n#include "services/SCPI/SCPIGateValue.h"\n'
            + body + "\nstatic const scpi_command_t scpi_commands[] = {\n"
            + "\n".join(lines)
            + "\n    {.pattern = NULL, .callback = NULL, .tag = 0},\n};\n"
            "const scpi_command_t *table(void) { return scpi_commands; }\n")


def run(body, rows, lists=None, extra=None, variants=None):
    srcs = {"scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
            "services/SCPI/SCPIInterface.c": unit(body, rows)}
    srcs.update(extra or {})
    return A.run_texts(srcs, lists, variants)


ONE = """
static scpi_result_t One(scpi_t *context) {
    SCPI_Parameter(context, NULL, 1);
    return 0;
}
"""


def main():
    fails = []

    def ck(name, cond, detail=""):
        print("%s  %s%s" % ("PASS" if cond else "FAIL", name,
                            "" if cond else "  -- %s" % (detail,)))
        if not cond:
            fails.append(name)

    def has(problems, text):
        return any(text in p for p in problems)

    # ---- the cleaner keeps line numbers and removes only GNU syntax --------
    src = ('int a;\n__asm__ volatile ("x(\\")\\n"\n ::: "memory");\n'
           'int b __attribute__((aligned(4), section(")")));\n'
           'const char *s = "__attribute__((x))";\n')
    out = A.clean(src)
    ck("clean: line count is kept", out.count("\n") == src.count("\n"),
       repr(out))
    ck("clean: asm and attribute removed, parens in strings respected",
       "asm" not in out and "aligned" not in out and "int b" in out, out)
    ck("clean: a string literal is not touched",
       '"__attribute__((x))"' in out, out)
    out = A.clean("void *f(void *p) { return ((__typeof__(p)*)p); }\n")
    ck("clean: __typeof__(expr) becomes a type the parser takes",
       "((struct __scpi_bound_typeof*)p)" in out, out)

    # ---- green controls ----------------------------------------------------
    r, p = run(ONE, [("ONE", "One", "SCPI_MAXP(1)")])
    ck("green: one read, SCPI_MAXP(1)", not p and r["ONE"][0] == 1, p)
    r, p = run(ONE + """
static scpi_result_t Two(scpi_t *context) {
    One(context); One(context); return 0;
}
""", [("ONE", "One", "SCPI_MAXP(1)"), ("TWO", "Two", "SCPI_MAXP(2)")])
    ck("green: a reader called twice counts twice", not p and
       r["TWO"][0] == 2, p)
    r, p = run(ONE + """
static scpi_result_t Run(scpi_t *c, scpi_result_t (*body)(scpi_t *)) {
    return body(c);
}
static scpi_result_t Ran(scpi_t *context) { return Run(context, One); }
""", [("ONE", "One", "SCPI_MAXP(1)"), ("RAN", "Ran", "SCPI_MAXP(1)")])
    ck("green: a runner calling its body once", not p and r["RAN"][0] == 1,
       p)
    r, p = run(ONE, [("ONE", "One", "SCPI_MAXP(0)")])
    ck("red: a row declaring less than its callback reads",
       has(p, "a VALID command would be refused"), p)

    # ---- r7: a #define that dispatches through the command table -----------
    body = ONE + """
static const scpi_command_t scpi_commands[];
#define DISPATCH(c) scpi_commands[0].callback(c)
static scpi_result_t Via(scpi_t *context) { DISPATCH(context); return 0; }
"""
    r, p = run(body, [("ONE", "One", "SCPI_MAXP(1)"),
                      ("VIA", "Via", "SCPI_MAXP(0)")])
    ck("r7: a macro dispatching through the table fails the check",
       has(p, "calls a `callback` member with its scpi_t* context"), p)

    # ---- r7: SCPI_MAXP(010) is octal, read exactly as C reads it -----------
    eight = "static scpi_result_t Eight(scpi_t *context) {\n" + \
        "    SCPI_Parameter(context, NULL, 1);\n" * 8 + "    return 0;\n}\n"
    r, p = run(eight, [("E", "Eight", "SCPI_MAXP(010)")])
    ck("r7: SCPI_MAXP(010) decodes to 8 and matches 8 reads",
       not p and r["E"][3] == 8, p)
    r, p = run(eight.replace("return 0;", "SCPI_Parameter(context, NULL, 1);"
                             " SCPI_Parameter(context, NULL, 1); return 0;"),
               [("E", "Eight", "SCPI_MAXP(010)")])
    ck("r7: ...and 10 reads against SCPI_MAXP(010) is refused, not passed",
       has(p, "decodes to SCPI_MAXP(8) but its callback can read 10"), p)

    # ---- r7: a computed goto does not parse: fail-closed -------------------
    r, p = (None, None)
    try:
        r, p = run(ONE + """
static scpi_result_t Jump(scpi_t *context) {
    void *where = &&again;
again:
    SCPI_Parameter(context, NULL, 1);
    goto *where;
}
""", [("ONE", "One", "SCPI_MAXP(1)"), ("J", "Jump", "SCPI_MAXP(1)")])
        ck("r7: a computed goto fails the check (fail-closed)",
           has(p, "does not parse as C"), p)
    except A.Refused as exc:
        ck("r7: a computed goto fails the check (fail-closed)",
           "does not parse" in str(exc), str(exc))

    # ---- r8: a %:define digraph directive ----------------------------------
    r, p = run("""
%:define READ2(c) SCPI_Parameter(c, NULL, 1); SCPI_Parameter(c, NULL, 1)
static scpi_result_t Di(scpi_t *context) { READ2(context); return 0; }
""", [("DI", "Di", "SCPI_MAXP(1)")])
    ck("r8: a %:define macro is expanded, its 2 reads counted",
       r["DI"][0] == 2 and has(p, "can read 2"), p)

    # ---- r8: a GNU named variadic macro ------------------------------------
    r, p = run("""
#define READS(c, args...) SCPI_Parameter(c, args); SCPI_Parameter(c, args)
static scpi_result_t Va(scpi_t *context) { READS(context, NULL, 1); return 0; }
""", [("VA", "Va", "SCPI_MAXP(2)")])
    ck("r8: a GNU named variadic macro is expanded (2 reads, green)",
       not p and r["VA"][0] == 2, p)

    # ---- r9: a loop body that begins with a label --------------------------
    loop = """
static scpi_result_t Lp(scpi_t *context) {
    int i;
    for (i = 0; i < 3; i++) {
again:
        SCPI_Parameter(context, NULL, 1);
    }
    return 0;
}
"""
    r, p = run(loop, [("LP", "Lp", "SCPI_MAXP(1)")])
    ck("r9: a read in a loop whose body starts with a label is unbounded",
       r["LP"][0] is None and has(p, "in a loop"), p)
    r, p = run(loop.replace("for (i = 0; i < 3; i++) {", "{"),
               [("LP", "Lp", "SCPI_MAXP(1)")])
    ck("r9: ...its twin without the loop is bounded at 1", not p and
       r["LP"][0] == 1, p)

    # ---- r9: a void * context helper reading through a macro ---------------
    r, p = run("""
#define READ(c) SCPI_Parameter(c, NULL, 1)
static int Helper(void *p) { return READ((scpi_t *)p); }
static scpi_result_t Vp(scpi_t *context) { Helper(context); return 0; }
""", [("VP", "Vp", "SCPI_MAXP(1)")])
    ck("r9: a void * helper's read through a cast is unbounded",
       r["VP"][0] is None and has(p, "not its scpi_t* context"), p)

    # ---- the rest of the model, on the AST ---------------------------------
    r, p = run("""
static scpi_result_t Bk(scpi_t *context) {
    int n = 0;
top:
    SCPI_Parameter(context, NULL, 1);
    if (++n < 3) goto top;
    return 0;
}
""", [("BK", "Bk", "SCPI_MAXP(1)")])
    ck("a backward goto around a read is a loop", r["BK"][0] is None, p)
    r, p = run("""
static scpi_result_t Wc(scpi_t *context) {
    while (SCPI_Parameter(context, NULL, 0)) { }
    return 0;
}
""", [("WC", "Wc", "SCPI_MAXP(1)")])
    ck("a read in a while condition is a loop", r["WC"][0] is None, p)
    r, p = run("""
static scpi_result_t Rc(scpi_t *context) {
    SCPI_Parameter(context, NULL, 1);
    return Rc(context);
}
""", [("RC", "Rc", "SCPI_MAXP(1)")])
    ck("recursion through a reader is unbounded",
       r["RC"][0] is None and has(p, "recursion"), p)
    r, p = run(ONE + """
static scpi_result_t (*stash)(scpi_t *);
static scpi_result_t St(scpi_t *context) { stash = One; return 0; }
""", [("ONE", "One", "SCPI_MAXP(1)"), ("ST", "St", "SCPI_MAXP(0)")])
    ck("a reader's address stored is refused",
       has(p, "takes the address of the reader One"), p)
    r, p = run(ONE + """
static scpi_result_t Al(scpi_t *context) {
    scpi_t *alias = context;
    return One(alias);
}
""", [("ONE", "One", "SCPI_MAXP(1)"), ("AL", "Al", "SCPI_MAXP(1)")])
    ck("a reader given an alias of the context is unbounded",
       r["AL"][0] is None, p)
    r, p = run("""
void Elsewhere(scpi_t *c);
static scpi_result_t Un(scpi_t *context) { Elsewhere(context); return 0; }
""", [("UN", "Un", "SCPI_MAXP(0)")])
    ck("the context handed to an undefined function fails the check",
       has(p, "hands its scpi_t* to Elsewhere"), p)
    r, p = run("""
void Elsewhere(scpi_t *c);
static scpi_result_t Un(scpi_t *context) { Elsewhere(context); return 0; }
""", [("UN", "Un", "SCPI_MAXP(1)")],
        extra={"other.c": '#include "scpi.h"\n#include "services/SCPI/'
               'SCPIGateValue.h"\nvoid Elsewhere(scpi_t *c) '
               '{ SCPI_Parameter(c, NULL, 1); }\n'})
    ck("...defined in another unit, it is found and counted",
       not p and r["UN"][0] == 1, p)

    # ---- audit r1 of the AST checker: what it simplifies, it must prove -----
    def both(name, rows, red, red_text, green, green_bound=1):
        """`red` must fail with `red_text`; its twin `green` must pass."""
        try:
            _r, p = run(red, rows[0])
        except A.Refused as exc:
            p = [str(exc)]
        ck("r1: %s" % name, has(p, red_text), p)
        r, p = run(green, rows[1])
        ck("r1: ...green twin: %s" % name,
           not p and r["X"][0] == green_bound, p)

    def cb(body, pre=""):
        return pre + ("static scpi_result_t X(scpi_t *context) {\n%s\n"
                      "    return 0;\n}\n" % body)

    def row(n):
        return [("X", "X", "SCPI_MAXP(%d)" % n)]
    read = "    SCPI_Parameter(context, NULL, 1);"
    both("asm goto, a branch the tree cannot show, is refused",
         (row(1), row(1)),
         cb('    int n = 0;\nagain:\n%s\n    if (++n < 3) __asm__ goto '
            '("b %%l0" : : : : again);' % read), "asm goto",
         cb('    int n = 0;\n%s\n    __asm__ volatile ("nop" : "=r" (n) '
            ': "r" ((int) (n)));' % read))
    both("a read in an asm operand is refused", (row(0), row(1)),
         cb('    __asm__ volatile ("" : : "r" '
            '(SCPI_Parameter(context, NULL, 1)));'),
         "contains a call to SCPI_Parameter",
         cb('    int v = SCPI_Parameter(context, NULL, 1);\n'
            '    __asm__ volatile ("" : : "r" (v));'))
    both("a read in a typeof array bound is refused", (row(0), row(1)),
         cb("    __typeof__(int[SCPI_Parameter(context, NULL, 1) + 1]) a;"),
         "contains a call to SCPI_Parameter",
         cb("    __typeof__(int[4]) a;\n" + read))
    both("a read in a va_arg operand is refused", (row(0), row(1)),
         cb("    int v = __builtin_va_arg(*Pick(SCPI_Parameter(context, "
            "NULL, 1)), int);", "__builtin_va_list *Pick(int n);\n"),
         "which the parser would not see",
         cb("    __builtin_va_list ap;\n    int v = __builtin_va_arg(ap, "
            "int);\n" + read))
    both("a cleanup attribute is refused", (row(1), row(1)),
         cb("    int v __attribute__((cleanup(Done)));\n" + read,
            "static void Done(int *p) { }\n"), "cleanup attribute",
         cb("    int v __attribute__((unused));\n" + read))
    both("a read inside assert() is counted, as XC32 evaluates it",
         (row(0), row(1)),
         cb("    assert(SCPI_Parameter(context, NULL, 1));",
            "#include <assert.h>\n"), "can read 1",
         cb("    assert(SCPI_Parameter(context, NULL, 1));",
            "#include <assert.h>\n"))
    both("a read in a do/while (1) is a loop; do/while (0) runs once",
         (row(1), row(1)),
         cb("    do { SCPI_Parameter(context, NULL, 1); } while (1);"),
         "in a loop",
         cb("    do { SCPI_Parameter(context, NULL, 1); } while (0);"))

    # A cast pattern is a live row, checked like any other.
    for n, ok in ((0, False), (1, True)):
        src = unit(cb(read), row(n)).replace(
            '.pattern = "X"', '.pattern = (const char *)"X"')
        r, p = A.run_texts({
            "scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
            "services/SCPI/SCPIInterface.c": src})
        ck("r1: a cast pattern is checked (SCPI_MAXP(%d) %s)"
           % (n, "passes" if ok else "fails"), "X" in r and (not p) == ok, p)
    try:
        A.run_texts({
            "scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
            "services/SCPI/SCPIInterface.c": unit(cb(read), row(1)).replace(
                "{.pattern = NULL, .callback = NULL, .tag = 0},",
                "{.pattern = NULL, .callback = NULL, .tag = 0},\n"
                '    {.pattern = "Y", .callback = X, .tag = SCPI_MAXP(1)},')})
        ck("r1: a row after the NULL terminator is refused", False, "accepted")
    except A.Refused as exc:
        ck("r1: a row after the NULL terminator is refused",
           "after the NULL terminator" in str(exc), str(exc))

    # A tag whose C value needs a conversion rule is refused, never guessed.
    two = cb(read + "\n" + read)
    for tag in ("(unsigned char)SCPI_MAXP(1) | SCPI_MAXP(0)",
                "SCPI_MAXP(1) | (unsigned char)SCPI_MAXP(2)",
                "(int)(SCPI_MAXP(1) | (1ULL << 63))",
                "(__typeof__((unsigned char)0))SCPI_MAXP(2)",
                "SCPI_MAXP(2) | 0x100000000", "SCPI_MAXP(2) | (1 >> 40)",
                "SCPI_MAXP(2) & ~0x1", "SCPI_MAXP(2) << 40"):
        try:
            _r, p = run(two, [("X", "X", tag)])
            ck("r1: tag `%s` is refused" % tag, False, p)
        except A.Refused as exc:
            ck("r1: tag `%s` is refused" % tag,
               "not a constant expression" in str(exc), str(exc))
    r, p = run(two, [("X", "X", "SCPI_TAG_STREAM_OK | SCPI_MAXP(2)")])
    ck("r1: ...the forms the table uses still decode", not p, p)

    # Two configurations that share include paths keep their own base text.
    tmp = tempfile.mkdtemp(prefix="scpi_param_bound_ast_")
    try:
        files = {
            "scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
            "helper.c": '#include "scpi.h"\nvoid Help(scpi_t *c) {\n'
                        "#ifdef BOARD_A\n    SCPI_Parameter(c, NULL, 1);\n"
                        "#endif\n}\n",
            "services/SCPI/SCPIInterface.c": unit(
                "void Help(scpi_t *c);\n" +
                cb("    Help(context);\n#ifdef DBG\n    Help(context);\n"
                   "#endif"), row(1))}
        for rel, text in files.items():
            path = os.path.join(tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(text)
        us = ["helper.c", "services/SCPI/SCPIInterface.c"]
        for order in (("BOARD_A", "BOARD_B"), ("BOARD_B", "BOARD_A")):
            r, p, _u = A.run(lists=({}, {}, {}),
                             variants=({"dbg": ["DBG=1"]}, set()),
                             confs={"c%d" % k: (us, [tmp], [m])
                                    for k, m in enumerate(order)}, cwd=tmp)
            ck("r1: a variant reuses only its OWN configuration's base text "
               "(%s first)" % order[0], r["X"][0] == 2 and
               has(p, "can read 2"), (r["X"], p))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # ---- build variants and the drift guard (variants.txt) -----------------
    hook = """
static scpi_result_t Hk(scpi_t *context) {
#ifdef TEST_ONLY_HOOK
    SCPI_Parameter(context, NULL, 1);
#endif
    return 0;
}
"""
    r, p = run(hook, [("HK", "Hk", "SCPI_MAXP(1)")])
    ck("drift: an #if on a macro no build defines fails the check",
       has(p, "tests TEST_ONLY_HOOK, which no configuration"), p)
    r, p = run(hook, [("HK", "Hk", "SCPI_MAXP(1)")],
               variants=({"hook": ["TEST_ONLY_HOOK=1"]}, set()))
    ck("variant: a listed test build's read is in the bound (green at 1)",
       not p and r["HK"][0] == 1, p)
    r, p = run(hook, [("HK", "Hk", "SCPI_MAXP(1)")],
               variants=({}, {"TEST_ONLY_HOOK"}))
    ck("never: a macro listed as never built leaves the read out (bound 0, "
       "so SCPI_MAXP(1) is too lenient)",
       r["HK"][0] == 0 and has(p, "too lenient"), p)
    r, p = run(hook.replace("TEST_ONLY_HOOK", "DEFINED_HERE"),
               [("HK", "Hk", "SCPI_MAXP(1)")],
               extra={"services/SCPI/opts.h": "#define DEFINED_HERE 1\n"})
    ck("drift: a macro the tree defines somewhere is accounted for "
       "(no drift finding)", not has(p, "tests DEFINED_HERE"), p)

    # ---- the committed variants file parses, every entry with a reason ------
    v, nv = A.read_variants()
    ck("variants.txt: parses, with the debug and crash-hook variants",
       "debug" in v and "crash-hook" in v and "__cplusplus" in nv, (v, nv))

    print("--self-test: %s (%d failed)" % ("PASS" if not fails else "FAIL",
                                          len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
