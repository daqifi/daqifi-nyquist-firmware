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
    def both(name, rows, red, red_text, green, green_bound=1, rnd="r1"):
        """`red` must fail with `red_text`; its twin `green` must pass."""
        try:
            _r, p = run(red, rows[0])
        except A.Refused as exc:
            p = [str(exc)]
        ck("%s: %s" % (rnd, name), has(p, red_text), p)
        r, p = run(green, rows[1])
        ck("%s: ...green twin: %s" % (rnd, name),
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
            ': "r" ((int) n));' % read))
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
            ck("r1: each configuration is analysed with its own macros "
               "(%s first)" % order[0], r["X"][0] == 2 and
               has(p, "can read 2"), (r["X"], p))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # ---- audit r2, and the construct list drawn up after it ----------------
    def two(name, rows, red, red_text, green, green_bound=1):
        both(name, rows, red, red_text, green, green_bound, "r2")

    for how, callee in (("parenthesised", "(SCPI_Parameter)"),
                        ("dereferenced", "(*SCPI_Parameter)"),
                        ("indexed", "fns[0]")):
        two("a %s callee in an asm operand is refused" % how,
            (row(0), row(1)),
            cb('    __asm__ volatile ("" : : "r" (%s(context, NULL, 1)));'
               % callee), "parenthesised or indexed callee",
            cb('    int v = SCPI_Parameter(context, NULL, 1);\n'
               '    __asm__ volatile ("" : [o] "=r" (v) : "0" (v));'))
    two("a command reaching a helper as its parameter is refused",
        (row(1), row(1)),
        cb("    Run(Get(), context);\n" + read,
           "const scpi_command_t *Get(void);\n"
           "static int Run(const scpi_command_t *cmd, scpi_t *c) {\n"
           "    scpi_t *alias = c;\n    return cmd->callback(alias);\n}\n"),
        "uses a command's `callback` other than by comparing it",
        cb("    Run(Get(), context);\n" + read,
           "const scpi_command_t *Get(void);\n"
           "static int Run(const scpi_command_t *cmd, scpi_t *c) {\n"
           "    return cmd->callback == NULL;\n}\n"))
    two("a read in a parameter's array bound is counted", (row(0), row(1)),
        cb("    int a[4];\n    H(context, a);",
           "static void H(scpi_t *c, int a[1 + SCPI_Parameter(c, 0, 1)]) "
           "{ }\n"), "can read 1",
        cb("    int a[4];\n    H(context, a);",
           "static void H(scpi_t *c, int a[1 + SCPI_Parameter(c, 0, 1)]) "
           "{ }\n"))
    again = ("#define NDEBUG\n#include <assert.h>\n#undef NDEBUG\n"
             "#include <assert.h>\n")
    two("assert is redefined at every include", (row(0), row(1)),
        cb("    assert(SCPI_Parameter(context, NULL, 1));", again),
        "can read 1",
        cb("    assert(SCPI_Parameter(context, NULL, 1));", again))
    # A reader named in text the cleaner drops, with nothing that looks like
    # a call. The green twin drops the same construct without the name.
    for how, pre, body in (
            ("an alias attribute", "int Al(void *c, void *p, int m) "
             '__attribute__((alias("SCPI_" "%s")));\n', ""),
            ("#pragma weak", "#pragma weak Al = SCPI_%s\n", ""),
            ("an asm template", "", '    __asm__ volatile ("jal SCPI_%s");\n'),
            ("an asm operand", "", '    void *f;\n    __asm__ volatile ("" : '
             '"=r" (f) : "0" (SCPI_%s));\n')):
        def fill(word):
            return cb((body % word if body else "") + read,
                      pre % word if pre else "")
        two("a reader named in %s is refused" % how, (row(1), row(1)),
            fill("Parameter"), "names the reader SCPI_Parameter in an",
            fill("Other"))
    two("a read in a statement expression is counted, in a loop too",
        (row(1), row(1)),
        cb("    int v = ({ while (more()) { SCPI_Parameter(context, NULL, 1);"
           " } 1; });", "int more(void);\n"), "in a loop",
        cb("    int v = ({ SCPI_Parameter(context, NULL, 1); });"))
    two("setjmp is refused", (row(1), row(1)),
        cb("    setjmp(buf);\n" + read, "int setjmp(int *b);\n"
           "static int buf[8];\n"), "a jump the bound cannot follow",
        cb("    other(buf);\n" + read, "int other(int *b);\n"
           "static int buf[8];\n"))
    store = ("static scpi_t *saved;\n"
             "static void Help(scpi_t *c) { SCPI_Parameter(c, NULL, 1); }\n")
    two("a read through a stored context, via a helper, is refused",
        (row(0), row(1)),
        cb("    saved = context;", store +
           "void Task(void) { Help(saved); }\n"),
        "that is not its own context; a read through a stored context",
        cb("    saved = context;\n    Help(context);", store +
           "void Task(void) { }\n"))
    two("the offset of a command's callback is refused", (row(1), row(1)),
        cb("    int o = offsetof(scpi_command_t, callback);\n" + read,
           "#include <stddef.h>\n"), "takes the offset of a command's",
        cb("    int o = offsetof(scpi_command_t, tag);\n" + read,
           "#include <stddef.h>\n"))
    for how, bad in (
            ("_Generic", "    int v = _Generic(1, int: 1, default: 2);"),
            ("a computed goto", "    void *p = &&l;\n    goto *p;\nl: ;"),
            ("a nested function", "    int n(void) { return 1; }"),
            ("a case range", "    switch (1) { case 1 ... 3: break; }"),
            ("__label__", "    __label__ l;\nl: ;"),
            ("__auto_type", "    __auto_type v = 1;")):
        try:
            _r, p = run(cb(bad + "\n" + read), row(1))
        except A.Refused as exc:
            p = [str(exc)]
        ck("r2: %s is refused, not guessed" % how,
           has(p, "does not parse as C"), p)
    keep = A._KNOWN_NODES
    A._KNOWN_NODES = keep - {"Switch"}
    try:
        _r, p = run(cb("    switch (1) { default: break; }\n" + read), row(1))
    except A.Refused as exc:
        p = [str(exc)]
    finally:
        A._KNOWN_NODES = keep
    ck("r2: an AST node the model does not know is refused",
       has(p, "a Switch node, which the model does not know"), p)
    for how, old, new, text in (
            ("mixing named and positional members", ", .tag = SCPI_MAXP(1)}",
             ", SCPI_MAXP(1)}", "mixing named and positional"),
            ("with a member the model does not know",
             ", .tag = SCPI_MAXP(1)}", ", .tag = SCPI_MAXP(1), .more = 1}",
             "a row member other than")):
        src = unit(cb(read), row(1))
        try:
            _r, p = A.run_texts({
                "scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
                "services/SCPI/SCPIInterface.c": src.replace(old, new)})
        except A.Refused as exc:
            p = [str(exc)]
        ck("r2: a row %s is refused" % how,
           src.count(old) == 1 and has(p, text), p)
    r, p = run(cb(read), row(1), extra={"other.c": '#include "gone.h"\n'})
    ck("r2: a unit that does not preprocess fails the check, whatever it "
       "names", has(p, "other.c: the preprocessor failed"), p)

    # A variant's macro reached only through a configuration macro's value,
    # or through a pasted name, changes no source text that names it.
    for how, cond, conf in (
            ("another macro's value", "ENABLE_HOOK", "ENABLE_HOOK=THE_HOOK"),
            ("a pasted name", "JOIN(THE_, HOOK)", "BOARD=1")):
        tmp = tempfile.mkdtemp(prefix="scpi_param_bound_ast_")
        try:
            files = {
                "scpi.h": HEADER, "services/SCPI/SCPIGateValue.h": GATE,
                "services/SCPI/SCPIInterface.c": unit(
                    "#define JOIN2(a, b) a##b\n#define JOIN(a, b) "
                    "JOIN2(a, b)\n" + cb("#if %s\n%s\n#endif"
                                         % (cond, read)), row(0))}
            for rel, text in files.items():
                path = os.path.join(tmp, rel)
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "w", encoding="utf-8") as fh:
                    fh.write(text)
            r, p, _u = A.run(lists=({}, {}, {}),
                             variants=({"v": ["THE_HOOK=1"]}, set()),
                             confs={"c": (["services/SCPI/SCPIInterface.c"],
                                          [tmp], [conf])}, cwd=tmp)
            ck("r2: a variant macro reached through %s is analysed" % how,
               r["X"][0] == 1 and has(p, "can read 1"), (r["X"], p))
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    # Project flags the analysis does not pass on are refused.
    def project(conf_extra="", item=""):
        return ('<r>' + "".join("<itemPath>../src/u%d.c</itemPath>" % k
                                for k in range(60)) +
                '<conf name="c"><C32><property key="extra-include-directories"'
                ' value="../src"/><property key="preprocessor-macros" '
                'value="A;B"/>%s</C32>%s</conf></r>' % (conf_extra, item))

    def own(inner, path="../src/u1.c"):
        return '<item path="%s" ex="false"><C32>%s</C32></item>' % (path,
                                                                   inner)
    same = ('<property key="extra-include-directories" value="../src"/>'
            '<property key="preprocessor-macros" value="A;B"/>')
    for how, xml, text in (
            ("no override", project(), None),
            ("a file repeating the flags, plus a warning", project(
                "", own(same + '<appendMe value="-Wno-error=x"/>')), None),
            ("a file with its own macros", project("", own(
                same.replace("A;B", "A;HOOK"))), "its own preprocessor"),
            ("a file with -D in its options", project("", own(
                same + '<appendMe value="-DHOOK"/>')), "-DHOOK"),
            ("a configuration with -include", project(
                '<appendMe value="-include x.h"/>'), "-include"),
            ("-Wp, which passes a -D", project(
                '<appendMe value="-Wp,-DHOOK"/>'), "-Wp,-DHOOK"),
            ("a C++ unit", project().replace("u2.c", "u2.cpp"), "u2.cpp")):
        tmp = tempfile.mkdtemp(prefix="scpi_param_bound_ast_")
        try:
            d = os.path.join(tmp, "firmware", "daqifi.X", "nbproject")
            os.makedirs(d)
            with open(os.path.join(d, "configurations.xml"), "w",
                      encoding="utf-8") as fh:
                fh.write(xml)
            try:
                got = "read %d units" % len(A.configurations(tmp)["c"][0])
            except A.Refused as exc:
                got = str(exc)
            ck("r2: project flags: %s" % how,
               got == "read 60 units" if text is None else text in got, got)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    # An assembly file that names a reader.
    tmp = tempfile.mkdtemp(prefix="scpi_param_bound_ast_")
    try:
        for name, text in (("a.S", "  jal Help\n"), ("b.S", "  jal Other\n")):
            with open(os.path.join(tmp, name), "w", encoding="utf-8") as fh:
                fh.write(text)
        p = A.assembly_problems([os.path.join(tmp, n) for n in
                                 ("a.S", "b.S")], {"Help"})
        ck("r2: an assembly file naming a reader fails, another does not",
           len(p) == 1 and "a.S names the reader Help" in p[0], p)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    ck("r2: the project's assembly files are found",
       len(A.assembly_files()) >= 3 and
       all(os.path.exists(f) for f in A.assembly_files()),
       A.assembly_files())
    r, p = run(cb("#ifdef __OPTIMIZE__\n%s\n#endif" % read), row(1))
    ck("r2: an #if on the optimisation level is reported",
       has(p, "tests __OPTIMIZE__"), p)

    # The rest of the construct list: (what, code, row's n, text expected).
    more = "int more(void);\n"
    one = "SCPI_Parameter(context, NULL, 1);"
    for how, src, n, want in (
            ("a K&R definition", cb("    Old(context);", "static int Old(c) "
             "scpi_t *c; { SCPI_Parameter(c,0,1); SCPI_Parameter(c,0,1); "
             "return 0; }\n"), 1, "can read 2"),
            ("a conditional callee", cb("    (more() ? One : One)(context);",
             ONE + more), 1, "takes the address of the reader One"),
            ("a comma callee", cb("    (0, One)(context);", ONE), 1,
             "takes the address of the reader One"),
            ("a dereferenced callee", cb("    (*SCPI_Parameter)(context, 0, "
             "1);"), 0, "a computed callee"),
            ("a backward goto", cb("again:\n" + read +
             "\n    if (more()) goto again;", more), 1, "in a loop"),
            ("a loop made only of crossing gotos", cb(
                "    goto b;\na:\n    goto d;\nc:\n" + read + "\n    goto a;"
                "\nb:\n    goto c;\nd: if (more()) goto b;", more), 1,
             "in a loop"),
            ("mutual recursion", cb("    F(context, 3);",
             "static int G(scpi_t *c, int n);\nstatic int F(scpi_t *c, int n)"
             " { SCPI_Parameter(c,0,1); return n ? G(c, n) : 0; }\nstatic int "
             "G(scpi_t *c, int n) { return F(c, n - 1); }\n"), 1,
             "recursion through"),
            ("a reader in a local table", cb("    scpi_command_callback_t t[] "
             "= {One};\n    t[0](context);", ONE), 0,
             "takes the address of the reader One"),
            ("__builtin_choose_expr", cb("    __builtin_choose_expr(1, One, "
             "One)(context);", ONE), 0, "takes the address of the reader One"),
            ("a command built in a function", cb("    scpi_command_t t = "
             '{"Z", One, 0};\n    (void)t;', ONE), 0,
             "takes the address of the reader One"),
            ("a digraph macro", "%:define Q(c) SCPI_Parameter(c, NULL, 1)\n" +
             cb("    Q(context);"), 0, "can read 1"),
            ("a name split over two lines", cb("    SCPI_Para\\\nmeter("
             "context, NULL, 1);"), 0, "can read 1"),
            ("a helper that calls its argument twice", cb(
                "    Twice(One, context);", ONE + "static void Twice("
                "scpi_command_callback_t f, scpi_t *c) { f(c); f(c); }\n"), 1,
             "can read 2"),
            ("a read in a for condition", cb("    for (; " + one + " ) { }"),
             1, "in a loop"),
            ("a context inside a struct", cb(
                "    struct w { scpi_t *c; } w = {context};\n    W(&w);",
                "struct w2 { scpi_t *c; };\nstatic void W(void *p) { "
                "SCPI_Parameter(((struct w2 *)p)->c, NULL, 1); }\n"), 0,
             "that is not its scpi_t* context")):
        r, p = run(src, row(n))
        ck("list: %s" % how, has(p, want), p)
    r, p = run(cb("    for (" + one + " more(); ) { }", more), row(1))
    ck("list: a for's first part runs once (green at 1)",
       not p and r["X"][0] == 1, p)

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

    for how, opts, cond, want in (
            ("through another macro's value", "#define OPT_A UNKNOWN_HOOK\n",
             "#if OPT_A", "tests UNKNOWN_HOOK"),
            ("through a pasted name", "#define OPT_A P(UNKNOWN_, HOOK)\n"
             "#define P(a, b) a##b\n", "#if OPT_A", "P (pastes a name)"),
            ("that decides whether a tested macro is defined",
             "#ifdef UNKNOWN_HOOK\n#define OPT_A 1\n#endif\n",
             "#ifdef OPT_A", "tests UNKNOWN_HOOK"),
            ("that decides what a macro around a read expands to",
             "#ifdef UNKNOWN_HOOK\n#define RUN(x) x\n#else\n"
             "#define RUN(x)\n#endif\n", "RUN(SCPI_Parameter(context, 0, 1);)"
             "\n#if 0", "tests UNKNOWN_HOOK")):
        r, p = run('#include "opts.h"\n' + cb(cond + "\n" + read +
                                             "\n#endif"), row(0),
                   extra={"opts.h": opts})
        ck("r2: drift: an unknown macro %s is found" % how, has(p, want), p)
        r, p = run('#include "opts.h"\n' + cb(cond + "\n" + read +
                                             "\n#endif"), row(0),
                   extra={"opts.h": opts}, variants=({}, {"UNKNOWN_HOOK"}))
        ck("r2: ...listed as never built, it is accounted for",
           not has(p, "tests UNKNOWN_HOOK"), p)

    # ---- r3: a system macro the stub headers leave out ----------------------
    sysm = "#include <sys/sysmacros.h>\n"
    for what, body in (
            ("a call to a reader", "minor(One(context));"),
            ("SCPI_Parameter itself",
             "minor(SCPI_Parameter(context, 0, 1));"),
            ("a read deep in an expression", "major(1 + (One(context) | 2));"),
            ("a bare context", "makedev(context, 0);")):
        r, p = run(sysm + ONE + cb(body), row(1))
        ck("r3: %s in an undeclared call's operand is refused" % what,
           has(p, "which its unit does not declare"), p)
    r, p = run(sysm + ONE + "int Plain(int);\n" + cb("Plain(One(context));"),
               row(1))
    ck("r3: ...the same operand to a declared function counts once (green)",
       not p and r["X"][0] == 1, p)
    r, p = run(sysm + ONE + cb("int n = One(context); minor(n);"), row(1))
    ck("r3: ...and a plain value in an undeclared call is fine (green)",
       not p and r["X"][0] == 1, p)
    r, p = run("#include <string.h>\n" + ONE + cb(
        "strlen((const char *)context); One(context);"), row(1))
    ck("r3: ...strlen is a plain function in XC32 (green)",
       not p and r["X"][0] == 1, p)
    r, p = run(sysm + ONE + """
static scpi_result_t RunM(scpi_command_callback_t fn, scpi_t *c) {
    return minor(fn(c));
}
""" + cb("RunM(One, context);"), row(1))
    ck("r3: a runner that calls its pointer inside one is refused",
       has(p, "calls minor, which its unit does not declare"), p)

    # ---- r3: the stub headers' values are XC32's ----------------------------
    p = A.stub_problems()
    ck("r3: every macro the stub headers define is XC32's", not p, p)
    defs, plain = A.read_xc32_macros()
    ck("r3: ...and the fixture holds them, CHAR_MIN among them",
       len(defs) > 100 and defs["CHAR_MIN"] == (None, "(-128)") and
       "strlen" in plain, (len(defs), defs.get("CHAR_MIN")))
    for what, stub, want in (
            ("another value", dict(defs, CHAR_MIN=(None, "0")), "CHAR_MIN is"),
            ("a macro XC32 lacks", dict(defs, EXTRA=(None, "1")), "EXTRA is"),
            ("a missing macro", {n: d for n, d in defs.items()
                                 if n != "RAND_MAX"}, "RAND_MAX is missing"),
            ("another parameter list",
             dict(defs, va_end=("(a,b)", defs["va_end"][1])), "va_end is")):
        ck("r3: the stub check reports %s" % what,
           has(A.stub_problems(stub, (defs, plain)), want), want)
    ck("r3: the stub check reports a plain name that became a macro",
       has(A.stub_problems(defs, (defs, plain - {"strlen"})),
           "strlen is in PLAIN_LIBC"))
    loop = ("int n = 0; do { One(context); if (++n == 2) break; } "
            "while (%s);")
    r, p = run("#include <limits.h>\n" + ONE + cb(loop % "CHAR_MIN"), row(1))
    ck("r3: a loop on CHAR_MIN, -128 in XC32, has no bound",
       r["X"][0] is None and has(p, "in a loop"), p)
    r, p = run("#include <limits.h>\n" + ONE + cb(loop % "0"), row(1))
    ck("r3: ...the same loop on 0 runs once (green)",
       not p and r["X"][0] == 1, p)

    # ---- r3: a name that does not mean the function of that name ------------
    runners = ONE + """
typedef scpi_result_t (*runner_t)(scpi_command_callback_t, scpi_t *);
static scpi_result_t Run(scpi_command_callback_t f, scpi_t *c) {
    return f(c);
}
static scpi_result_t Many(scpi_command_callback_t f, scpi_t *c) {
    f(c); f(c); return f(c);
}
static scpi_result_t Two(scpi_t *c) { One(c); return One(c); }
"""
    r, p = run(runners + cb("Run(One, context);"), row(1))
    ck("r3: a runner called by its own name (green)",
       not p and r["X"][0] == 1, p)
    hid = "which is an object here and a function elsewhere"
    r, p = run(runners + cb("runner_t Run = Many; Run(One, context);"), row(1))
    ck("r3: a local pointer named like a function is refused", has(p, hid), p)
    r, p = run(runners + cb("{ runner_t Run = Many; Run(One, context); }"),
               row(1))
    ck("r3: ...in an inner block too", has(p, hid), p)
    r, p = run(runners + """
static scpi_result_t Via(runner_t Run, scpi_t *context) {
    return Run(One, context);
}
""" + cb("Via(Many, context);"), row(1))
    ck("r3: ...and a parameter", has(p, hid), p)
    r, p = run(runners + cb("scpi_command_callback_t One = Two; "
                            "Run(One, context);"), row(1))
    ck("r3: a pointer named like the reader it is passed as is refused",
       has(p, hid), p)
    r, p = run("#include \"scpi.h\"\n" + cb("""
    Run(One, context);""").replace("static scpi_result_t X", """
typedef scpi_result_t (*runner_t)(scpi_command_callback_t, scpi_t *);
extern runner_t Run;
scpi_result_t One(scpi_t *);
static scpi_result_t X"""), row(1), extra={
        "other.c": '#include "scpi.h"\n' + runners.replace(
            "static scpi_result_t One", "scpi_result_t One")})
    ck("r3: a file-scope pointer named like another unit's function is "
       "refused", has(p, hid), p)
    for what, body in (
            ("assigned", "context = gOther; One(context);"),
            ("stepped", "context++; One(context);"),
            ("given away by address", "Swap(&context); One(context);")):
        r, p = run(ONE + "static scpi_t *gOther; void Swap(scpi_t **);\n" +
                   cb(body), row(1))
        ck("r3: a context that is %s is refused" % what,
           has(p, "changes its scpi_t* context"), p)
    r, p = run(ONE + "static scpi_t *gOther;\n" + cb(
        "{ scpi_t *context = gOther; One(context); }"), row(1))
    ck("r3: a context redeclared in a block is refused",
       has(p, "redeclares its parameter context"), p)

    # ---- r3: an #if the drift guard did not read ----------------------------
    hook = "tests T_HOOK, which no configuration"
    for what, opening in (
            ("split after '#i'", "#i\\\nfdef T_HOOK"),
            ("split with a space after the backslash",
             "#if\\ \ndef T_HOOK"),
            ("whose macro name is split", "#ifdef T_H\\\nOOK"),
            ("spelled #elifdef", "#if 0\n#elifdef T_HOOK")):
        r, p = run(ONE + cb(opening + "\nOne(context);\n#endif"), row(0))
        ck("r3: drift: a directive %s is read" % what, has(p, hook), p)
    r, p = run(ONE + cb("%:ifdef T_HOOK\nOne(context);\n%:endif"), row(0))
    ck("r3: a digraph directive is refused", has(p, "the digraph `%:`"), p)
    r, p = run(ONE + cb('(void)"%:"; One(context);'), row(1))
    ck("r3: ...the same characters in a string are not (green)", not p, p)

    # A #1486-style hook in a helper that takes the context as void*: with the
    # hook off nothing in helper.c's preprocessed text gets it parsed.
    caller = "void Help(void *p);\n" + cb("Help((void *)context);")
    body = "SCPI_Parameter((scpi_t *)p, 0, 1);"
    helper = """
#ifdef %s
#include "scpi.h"
void Help(void *p) { %s }
#else
void Help(void *p) { }
#endif
"""
    files = {
        "in the file itself": {"helper.c": helper % ("T_HOOK", body)},
        "through a function-style switch": {
            "hooks.h": "#define HOOK_HELP() (T_HOOK)\n",
            "helper.c": '#include "hooks.h"\n' + (
                helper % ("T_HOOK", body)).replace("#ifdef T_HOOK",
                                                   "#if HOOK_HELP()")},
        "naming only a macro that reads": {
            "reads.h": "#define READ_ONE(c) SCPI_Parameter(c, 0, 1)\n",
            "helper.c": '#include "reads.h"\n' + helper % (
                "T_HOOK", "READ_ONE(p);")},
        "around an #include": {
            "impl.h": '#include "scpi.h"\nvoid Help(void *p) { %s }\n' % body,
            "helper.c": "#ifdef T_HOOK\n#include \"impl.h\"\n#else\n"
                        "void Help(void *p) { }\n#endif\n"}}
    for what, extra in files.items():
        r, p = run(caller, row(0), extra=extra)
        ck("r3: drift: a hook in an unparsed helper is found, %s" % what,
           has(p, hook), p)
        r, p = run(caller, row(0), extra=extra, variants=({}, {"T_HOOK"}))
        ck("r3: ...listed as never built, it is accounted for (green)",
           not has(p, hook), p)
    r, p = run('#include "opts.h"\n' + ONE + cb(loop % "AGAIN"), row(1),
               extra={"opts.h": "#ifdef T_HOOK\n#define AGAIN 1\n#else\n"
                                "#define AGAIN 0\n#endif\n"})
    ck("r3: drift: a hook that changes a loop's condition is found",
       has(p, hook), p)
    r, p = run('#include "opts.h"\n' + ONE + cb(loop % "AGAIN"), row(1),
               extra={"deep.h": "#ifdef T_HOOK\n#define OPT_A 1\n#endif\n",
                      "opts.h": "#include \"deep.h\"\n#ifdef OPT_A\n"
                                "#define AGAIN 1\n#else\n"
                                "#define AGAIN 0\n#endif\n"})
    ck("r3: drift: ...also when a second header decides it", has(p, hook), p)
    r, p = run(ONE + cb("One(context);"), row(1), extra={
        "lone.c": "#ifdef T_HOOK\nint a;\n#endif\nint b;\n"})
    ck("r3: ...a unit that leads to no SCPI code needs no entry (green)",
       not p, p)

    # ---- the committed variants file parses, every entry with a reason ------
    v, nv = A.read_variants()
    ck("variants.txt: parses, with the debug and crash-hook variants",
       "debug" in v and "crash-hook" in v and "__cplusplus" in nv, (v, nv))

    print("--self-test: %s (%d failed)" % ("PASS" if not fails else "FAIL",
                                          len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
