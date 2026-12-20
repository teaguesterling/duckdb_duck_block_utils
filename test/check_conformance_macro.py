#!/usr/bin/env python3
"""The published conformance macros must agree with the real validator.

vendor/duck_block_conformance.sql is pure SQL that consumers copy, because an
extension that vendors its own DuckDB submodule CANNOT LOAD duck_block_utils at all --
DuckDB matches extension ABI by exact version string, so a pin off the release tag
(`v1.5.5-dev154`) is refused by every route. Raised by the webbed session, whose
metadata blocks carried a NULL level for three major spec versions with nothing in a
position to object: the check that would have caught it was one they could not run.

So there are now TWO implementations of one rule, which is the shape that hid an
image's alt text in this very repo -- the reader wrote a fact twice, the exporter read
one copy, and a round trip through the pair looked perfect because the pair shares its
assumptions. Maintaining both carefully is not a defence. Comparing them is.

This runs both over one corpus and fails on ANY disagreement, in either direction.
"""

import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
MACROS = REPO / "vendor" / "duck_block_conformance.sql"

B = (
    "{{'kind':'{k}','element_type':{t},'content':{c},'level':{l},'encoding':'{e}',"
    "'attributes':MAP{{}},'element_order':{o}}}::duck_block"
)


def blk(k="block", t="'paragraph'", c="'x'", l="1", e="text", o="0"):
    return B.format(k=k, t=t, c=c, l=l, e=e, o=o)


# (name, SQL list expression). Each is run through BOTH implementations.
CASES = [
    ("plain paragraph", f"[{blk()}]"),
    ("nested one level", f"[{blk(t=chr(39)+'div'+chr(39), c='NULL')}, {blk(l='2', o='1')}]"),
    ("value kind", f"[{blk(k='value', t=chr(39)+'metadata'+chr(39), e='yaml')}]"),
    ("level 0", f"[{blk(l='0')}]"),
    ("NULL level", f"[{blk(l='NULL')}]"),
    ("level jump 1->3", f"[{blk(t=chr(39)+'div'+chr(39), c='NULL')}, {blk(l='3', o='1')}]"),
    # Level 0 is the document root and only that shape (spec: "Level 0 is the OPTIONAL
    # explicit document root, and nothing else may sit there"). #101: a NULL kind at
    # level 0 made duck_blocks_are_valid return NULL-then-true. #102: a level-0 root
    # read as "no previous element", so the jump to level 2 under it was not checked.
    (
        "NULL kind at level 0",
        f"[{blk(t=chr(39)+'document'+chr(39), c='NULL', l='0').replace(chr(39)+'block'+chr(39), 'NULL', 1)}]",
    ),
    (
        "level jump 0->2 under a document root",
        f"[{blk(t=chr(39)+'document'+chr(39), c='NULL', l='0')}, {blk(l='2', o='1')}]",
    ),
    ("duplicate element_order", f"[{blk()}, {blk(o='0')}]"),
    ("negative element_order", f"[{blk(o='-1')}]"),
    ("bad kind", f"[{blk(k='thing')}]"),
    ("bad encoding", f"[{blk(e='klingon')}]"),
    ("NULL element_type", f"[{blk(t='NULL')}]"),
    # Real reader output, not hand-built: the pair must agree on what a reader emits.
    # Captured from pandoc_ast_to_blocks() before the converter moved to panduck, and
    # proven equal to it on that build; the source AST is in each comment.
    # {"meta":{"title":{"t":"MetaString","c":"T"}},"blocks":[{"t":"Para","c":[{"t":"Str","c":"a "},{"t":"Strong","c":[{"t":"Str","c":"b"}]}]}]}
    (
        "reader: rich doc + metadata",
        "[{'kind':'block','element_type':'paragraph','content':'','level':1,'encoding':'text','attributes':MAP{},'element_order':0}::duck_block, "
        "{'kind':'inline','element_type':'text','content':'a ','level':2,'encoding':'text','attributes':MAP{},'element_order':1}::duck_block, "
        "{'kind':'inline','element_type':'bold','content':'','level':2,'encoding':'text','attributes':MAP{},'element_order':2}::duck_block, "
        "{'kind':'inline','element_type':'text','content':'b','level':3,'encoding':'text','attributes':MAP{},'element_order':3}::duck_block, "
        "{'kind':'value','element_type':'string','content':'T','level':1,'encoding':'text','attributes':MAP{'key': 'title'},'element_order':4}::duck_block]",
    ),
    # [{"t":"BulletList","c":[[{"t":"Plain","c":[{"t":"Str","c":"o"}]},{"t":"BulletList","c":[[{"t":"Plain","c":[{"t":"Str","c":"i"}]}]]}]]}]
    (
        "reader: nested list",
        "[{'kind':'block','element_type':'list','content':'','level':1,'encoding':'text','attributes':MAP{'list_type': 'bullet', 'ordered': 'false'},'element_order':0}::duck_block, "
        "{'kind':'block','element_type':'list_item','content':'','level':2,'encoding':'text','attributes':MAP{},'element_order':1}::duck_block, "
        "{'kind':'block','element_type':'plain','content':'o','level':3,'encoding':'text','attributes':MAP{},'element_order':2}::duck_block, "
        "{'kind':'block','element_type':'list','content':'','level':3,'encoding':'text','attributes':MAP{'list_type': 'bullet', 'ordered': 'false'},'element_order':3}::duck_block, "
        "{'kind':'block','element_type':'list_item','content':'i','level':4,'encoding':'text','attributes':MAP{},'element_order':4}::duck_block]",
    ),
]


# Cases whose VERDICT is pinned, not only the agreement. Two implementations that both
# return true for these would still agree, so equality alone cannot catch #101 coming back.
MUST_BE_INVALID = ("NULL kind at level 0", "level jump 0->2 under a document root")


def skip(reason: str) -> int:
    if os.environ.get("DUCK_BLOCK_CHECKS_STRICT") == "1":
        print(f"FAIL: {reason}")
        print("      DUCK_BLOCK_CHECKS_STRICT=1 is set, so a skipped check is a failed check.")
        return 1
    print(f"SKIP: {reason}")
    return 0


def duckdb_bin():
    """The build's duckdb shell with the build's extension LOADed, as an argv prefix.

    build/release/duckdb is NOT linked with duck_block_utils (measured: 0 functions
    LIKE 'duck_block%' in it, 186 after a LOAD), so calling it bare made every query
    here fail with "does not exist" and every count read 0. Same pattern as
    check_vocabulary_header.py: -unsigned and LOAD the .duckdb_extension from the SAME
    build directory. A build whose shell still has no duck_block function after that
    exits FAIL here, so a blind gate cannot read as a checked one.
    """
    for candidate in ("release", "debug"):
        binary = REPO / "build" / candidate / "duckdb"
        if not binary.exists():
            continue
        ext = REPO / "build" / candidate / "extension" / "duck_block_utils" / "duck_block_utils.duckdb_extension"
        cmd = [str(binary), "-unsigned", "-cmd", f"LOAD '{ext}';"]
        probe = subprocess.run(
            cmd
            + [
                "-noheader",
                "-list",
                "-c",
                "SELECT count(*) FROM duckdb_functions() WHERE function_name LIKE 'duck_block%';",
            ],
            capture_output=True,
            text=True,
        )
        count = probe.stdout.strip()
        if probe.returncode != 0 or not count.isdigit() or int(count) == 0:
            print(f"FAIL: {binary.relative_to(REPO)} with {ext.relative_to(REPO)} LOADed has no")
            print("      duck_block functions, so this check would compare nothing.")
            print("      " + (probe.stderr.strip()[:400] or f"count: {count!r}"))
            sys.exit(1)
        print(f"Loaded {ext.relative_to(REPO)}: {count} duck_block functions")
        return cmd
    return None


def main() -> int:
    duckdb = duckdb_bin()
    if duckdb is None:
        return skip("no built duckdb binary (run `make` first)")
    if not MACROS.exists():
        print(f"FAIL: {MACROS.relative_to(REPO)} is missing -- it is what consumers copy.")
        return 1

    script = [MACROS.read_text()]
    for name, expr in CASES:
        script.append(
            f"SELECT '{name}' AS case_name, "
            f"duck_blocks_validate({expr}).valid AS extension_says, "
            f"duck_blocks_are_valid({expr}) AS macro_says;"
        )
    proc = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input="\n".join(script),
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        print("FAIL: could not run the comparison\n" + proc.stderr.strip()[:800])
        return 1

    rows = [ln for ln in proc.stdout.splitlines() if "|" in ln]
    if len(rows) != len(CASES):
        print(f"FAIL: expected {len(CASES)} results, got {len(rows)}.")
        print("      A case that errors instead of returning a verdict is not a pass.")
        print("\n".join(rows[:5]))
        return 1

    print(f"Checking conformance/{MACROS.name} against duck_blocks_validate()")

    # The ERROR DETAIL, not just the verdict. Teague asked for validate-with-detail in
    # the vendorable file because panduck was bisecting a twelve-fixture gate by hand:
    # a boolean is the right thing for a gate and the wrong thing for a FAILING one.
    #
    # That makes duck_blocks_errors a second implementation of every rule the
    # validator reports, so it is compared rather than maintained -- as a SET, since
    # the two emit the same errors in different order and order is not a contract.
    broken = (
        "[{'kind':'block','element_type':'div','content':NULL,'level':1,'encoding':'text',"
        "'attributes':MAP{},'element_order':0}::duck_block,"
        "{'kind':'block','element_type':'paragraph','content':'x','level':3,'encoding':'text',"
        "'attributes':MAP{},'element_order':1}::duck_block,"
        "{'kind':'thing','element_type':'paragraph','content':'y','level':1,'encoding':'klingon',"
        "'attributes':MAP{},'element_order':1}::duck_block,"
        "{'kind':'block','element_type':'paragraph','content':'z','level':0,'encoding':'text',"
        "'attributes':MAP{},'element_order':-1}::duck_block]"
    )
    ext_err = subprocess.run(
        [
            *duckdb,
            "-noheader",
            "-list",
            "-c",
            f"SELECT e.element_order||'|'||e.field||'|'||e.message FROM (SELECT unnest("
            f"duck_blocks_validate({broken}).errors) AS e);",
        ],
        capture_output=True,
        text=True,
    )
    sql_err = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input=MACROS.read_text()
        + f"\nSELECT element_order||'|'||field||'|'||message FROM duck_blocks_errors({broken});",
        capture_output=True,
        text=True,
    )
    a = {l.strip() for l in ext_err.stdout.splitlines() if l.strip()}
    b = {l.strip() for l in sql_err.stdout.splitlines() if l.strip()}
    if not a:
        print("\nFAIL: the extension reported NO errors for the deliberately broken document.")
        print("      The comparison below would then pass for a SQL macro that reports none")
        print("      either -- two implementations agreeing that nothing is wrong.")
        return 1
    if a != b:
        print("\nFAIL: the SQL error detail differs from duck_blocks_validate().")
        for m in sorted(a - b):
            print(f"      extension reports, SQL does not: {m}")
        for m in sorted(b - a):
            print(f"      SQL reports, extension does not: {m}")
        print("      A consumer who cannot load the extension gets the SQL answer and no")
        print("      way to know it differs. Fix whichever is wrong.")
        return 1
    print(f"  error detail agrees on a broken document ({len(a)} errors, matched by content)")

    # The other direction: a VALID document must get NO error detail from either side.
    # The broken document above can only show a missing or different error, never an
    # extra one. Level 0 is legal for exactly one row, the explicit document root
    # (docs/duck_blocks_spec.md, "Level 0 is the OPTIONAL explicit document root"), so
    # a paragraph under that root is the shape where a blanket `level < 1` rule errs.
    rooted = "[" + blk(t="'document'", c="NULL", l="0") + ", " + blk(o="1") + "]"
    ext_ok = subprocess.run(
        [
            *duckdb,
            "-noheader",
            "-list",
            "-c",
            f"SELECT (duck_blocks_validate({rooted})).valid, len((duck_blocks_validate({rooted})).errors);",
        ],
        capture_output=True,
        text=True,
    )
    sql_ok = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input=MACROS.read_text()
        + f"\nSELECT element_order||'|'||field||'|'||message FROM duck_blocks_errors({rooted});",
        capture_output=True,
        text=True,
    )
    if ext_ok.returncode != 0 or ext_ok.stdout.strip() != "true|0":
        print("\nFAIL: duck_blocks_validate() does not accept a paragraph under a level-0 document root.")
        print("      " + (ext_ok.stderr.strip()[:400] or ext_ok.stdout.strip()))
        return 1
    extra = [l.strip() for l in sql_ok.stdout.splitlines() if l.strip()]
    if sql_ok.returncode != 0 or extra:
        print("\nFAIL: duck_blocks_errors() reports errors for a VALID document (a paragraph under")
        print("      a level-0 document root); duck_blocks_validate() reports none.")
        for m in extra:
            print(f"      SQL reports, extension does not: {m}")
        if sql_ok.returncode != 0:
            print("      " + sql_ok.stderr.strip()[:400])
        return 1
    print("  error detail agrees on a valid document under a level-0 root (0 errors)")

    # The file embeds the declared element_type names, because the extension can check
    # a type against the vocabulary and pure SQL cannot without a copy. A copy is
    # exactly what drifts -- so it is compared here rather than trusted, on the same
    # reasoning as the macros themselves.
    listed = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input=MACROS.read_text() + "\nSELECT unnest(duck_block_declared_types());",
        capture_output=True,
        text=True,
    )
    declared = subprocess.run(
        [*duckdb, "-noheader", "-list", "-c", "SELECT DISTINCT unnest(duck_block_type_names());"],
        capture_output=True,
        text=True,
    )
    in_file = {x.strip() for x in listed.stdout.split() if x.strip()}
    in_build = {x.strip() for x in declared.stdout.split() if x.strip()}
    if in_file != in_build:
        missing = sorted(in_build - in_file)
        extra = sorted(in_file - in_build)
        print("\nFAIL: the type list embedded in the conformance file has drifted from the build.")
        if missing:
            print(f"      declared by the build, absent from the file: {missing}")
            print("      A consumer running the file would report these as UNDECLARED -- a false")
            print("      positive against conforming data, which is how a check gets muted.")
        if extra:
            print(f"      in the file, no longer declared by the build: {extra}")
            print("      A consumer running the file would accept a type this build has removed.")
        print("      Regenerate the list from duck_block_type_names().")
        return 1
    print(f"  the file's embedded type list matches the build ({len(in_build)} names)")

    # The KIND list, same discipline, different axis. This was a literal in the macro
    # until 2026-09-01 -- and a literal enumerating two kinds is precisely the defect
    # the spec published: it leaves a conforming producer with nowhere to put a title.
    k_file = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input=MACROS.read_text() + "\nSELECT unnest(duck_block_declared_kinds());",
        capture_output=True,
        text=True,
    )
    k_build = subprocess.run(
        [*duckdb, "-noheader", "-list", "-c", "SELECT unnest(duck_block_kind_names());"],
        capture_output=True,
        text=True,
    )
    kf = {x.strip() for x in k_file.stdout.split() if x.strip()}
    kb = {x.strip() for x in k_build.stdout.split() if x.strip()}
    if kf != kb:
        print("\nFAIL: the KIND list embedded in the conformance file has drifted from the build.")
        print(f"      file: {sorted(kf)}\n      build: {sorted(kb)}")
        print("      A kind missing here makes the macro reject conforming data outright --")
        print("      which is what the two-kind version did to every metadata element.")
        return 1
    print(f"  the file's embedded kind list matches the build ({len(kb)}: {', '.join(sorted(kb))})")

    # The ENCODING list, third axis, same discipline. It was hardcoded in four places
    # across the repo before 2026-09-01, so `toml` was a five-file change with four
    # unchecked copies -- exactly the arithmetic that makes a copy dangerous.
    e_file = subprocess.run(
        [*duckdb, "-noheader", "-list"],
        input=MACROS.read_text() + "\nSELECT unnest(duck_block_declared_encodings());",
        capture_output=True,
        text=True,
    )
    e_build = subprocess.run(
        [*duckdb, "-noheader", "-list", "-c", "SELECT unnest(duck_block_encoding_names());"],
        capture_output=True,
        text=True,
    )
    ef = {x.strip() for x in e_file.stdout.split() if x.strip()}
    eb = {x.strip() for x in e_build.stdout.split() if x.strip()}
    if not eb:
        print("\nFAIL: could not read duck_block_encoding_names() from the build.")
        return 1
    if ef != eb:
        print("\nFAIL: the ENCODING list embedded in the conformance file has drifted.")
        print(f"      file: {sorted(ef)}\n      build: {sorted(eb)}")
        print("      An encoding missing here makes the macro reject conforming data;")
        print("      an extra one makes it accept data the build rejects.")
        return 1
    print(f"  the file's embedded encoding list matches the build ({len(eb)} values)")

    # THE ADVISORY RULES, compared by WHICH ELEMENTS they flag rather than by message
    # wording -- the two implementations phrase things differently and always will, and
    # comparing prose would make this brittle in the direction that gets it muted.
    #
    # Added because webbed asked whether the content rule applies to `figure` as well as
    # `list_item` (it does, universally) and the vendorable file had no way to say so:
    # validity accepted both shapes, so a producer who cannot load the extension had no
    # instrument expressing the preference at all.
    # Third element: MUST the rules say something? Without it, `a == b == set()`
    # passes -- so deleting a rule from BOTH implementations, or breaking the probe so
    # it stops matching, reads exactly like agreement. Silence is only evidence when the
    # probe could have produced noise.
    lint_docs = [
        (
            True,
            "lone plain under a figure",
            "[{'kind':'block','element_type':'figure','content':NULL,'level':1,'encoding':'text',"
            "'attributes':MAP{},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'plain','content':'t','level':2,'encoding':'text',"
            "'attributes':MAP{},'element_order':1}::duck_block]",
        ),
        (
            False,
            "legitimate plain beside a sibling",
            "[{'kind':'block','element_type':'section','content':NULL,'level':1,'encoding':'text',"
            "'attributes':MAP{},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'plain','content':'Lead','level':2,'encoding':'text',"
            "'attributes':MAP{},'element_order':1}::duck_block,"
            "{'kind':'block','element_type':'heading','content':'H','level':2,'encoding':'text',"
            "'attributes':MAP{'heading_level':'2'},'element_order':2}::duck_block]",
        ),
        (
            True,
            "pre-native table",
            "[{'kind':'block','element_type':'table','content':'[[\"h\"]]','level':1,'encoding':'json',"
            "'attributes':MAP{},'element_order':0}::duck_block]",
        ),
        (
            True,
            "deflist",
            "[{'kind':'block','element_type':'deflist','content':'x','level':1,"
            "'encoding':'text','attributes':MAP{},'element_order':0}::duck_block]",
        ),
        (
            True,
            "undeclared type",
            "[{'kind':'block','element_type':'frontmatter','content':'x','level':1,"
            "'encoding':'yaml','attributes':MAP{},'element_order':0}::duck_block]",
        ),
        (
            True,
            "frontmatter emitted after the body",
            "[{'kind':'block','element_type':'paragraph','content':'b','level':1,'encoding':'text',"
            "'attributes':MAP{},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'metadata','content':'t','level':1,'encoding':'yaml',"
            "'attributes':MAP{'role':'frontmatter'},'element_order':1}::duck_block]",
        ),
        (
            True,
            "a body block after kind='value' metadata",
            "[{'kind':'value','element_type':'string','content':'T','level':1,'encoding':'text',"
            "'attributes':MAP{'key':'title'},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'paragraph','content':'b','level':1,'encoding':'text',"
            "'attributes':MAP{},'element_order':1}::duck_block]",
        ),
        (
            False,
            "frontmatter first, values last -- the conforming shape",
            "[{'kind':'block','element_type':'metadata','content':'t','level':1,'encoding':'yaml',"
            "'attributes':MAP{'role':'frontmatter'},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'paragraph','content':'b','level':1,'encoding':'text',"
            "'attributes':MAP{},'element_order':1}::duck_block,"
            "{'kind':'value','element_type':'string','content':'T','level':1,'encoding':'text',"
            "'attributes':MAP{'key':'title'},'element_order':2}::duck_block]",
        ),
        # Captured from pandoc_ast_to_blocks('[{"t":"Para","c":[{"t":"Str","c":"x"}]}]').
        (
            False,
            "clean document",
            "[{'kind':'block','element_type':'paragraph','content':'x','level':1,'encoding':'text','attributes':MAP{},'element_order':0}::duck_block]",
        ),
        # Depth 3, because the pre-structural shape is worst at depth and the minimal case
        # understates it. webbed's reader emitted one top-level `list` PER NESTING LEVEL,
        # so the deepest text came back three times: ["L1L2L3"], ["L2L3"], ["L3"]. Measured
        # against the shipped v1.5.5 artifact 2026-09-01 -- the fusion webbed reported and
        # the duplication duckeye reported are the same defect seen from two depths.
        # All three elements must be flagged; a rule that fired only on the first would
        # tell a consumer the document had one bad list instead of three.
        (
            True,
            "pre-structural list, three levels deep",
            "[{'kind':'block','element_type':'list','content':'[\"L1L2L3\"]','level':1,'encoding':'json',"
            "'attributes':MAP{'list_type':'bullet'},'element_order':0}::duck_block,"
            "{'kind':'block','element_type':'list','content':'[\"L2L3\"]','level':1,'encoding':'json',"
            "'attributes':MAP{'list_type':'bullet'},'element_order':1}::duck_block,"
            "{'kind':'block','element_type':'list','content':'[\"L3\"]','level':1,'encoding':'json',"
            "'attributes':MAP{'list_type':'bullet'},'element_order':2}::duck_block]",
        ),
    ]
    for must_fire, name, doc in lint_docs:
        ext = subprocess.run(
            [
                *duckdb,
                "-noheader",
                "-list",
                "-c",
                f"SELECT w.element_order FROM (SELECT unnest(duck_blocks_lint({doc})) AS w) ORDER BY 1;",
            ],
            capture_output=True,
            text=True,
        )
        sql = subprocess.run(
            [*duckdb, "-noheader", "-list"],
            input=MACROS.read_text() + f"\nSELECT element_order FROM duck_blocks_warnings({doc}) ORDER BY 1;",
            capture_output=True,
            text=True,
        )
        # SORTED LISTS, not sets. `SELECT DISTINCT` threw away multiplicity, so two
        # implementations that flag the same element a different NUMBER of times --
        # one rule against two, or a rule accidentally duplicated -- compared equal.
        # duckeye hit the same shape from the other side on 2026-09-01: `grep -c`
        # counts LINES, so three findings rendered onto one line counted as one and
        # a guard reported FIXED with the defect fully present. Distinctness and
        # line-counting are the same mistake -- measuring something coarser than the
        # property and reading agreement off the coarser thing.
        a = sorted(x.strip() for x in ext.stdout.split() if x.strip())
        b = sorted(x.strip() for x in sql.stdout.split() if x.strip())
        if must_fire and not a:
            print(f"\nFAIL: nothing flagged `{name}`, and both implementations were silent.")
            print("      Agreement on silence is not agreement -- a rule deleted from both,")
            print("      or a probe that no longer matches, produces exactly this output.")
            return 1
        if not must_fire and a:
            print(f"\nFAIL: `{name}` is conforming and was flagged anyway at {a}.")
            print("      A rule that fires on correct data gets muted, and then it catches nothing.")
            return 1
        if a != b:
            print(f"\nFAIL: advisory rules disagree on `{name}`.")
            print(f"      extension flags element_order {a or 'none'};" f" SQL flags {b or 'none'}")
            print("      A producer who cannot load the extension gets the SQL answer and no")
            print("      way to know it differs -- which is the whole reason these rules exist.")
            return 1
    print(f"  advisory rules agree on {len(lint_docs)} documents, including a clean one")
    failed = False
    for row in rows:
        name, ext, mac = (p.strip() for p in row.split("|"))
        if name in MUST_BE_INVALID and (ext, mac) != ("false", "false"):
            failed = True
            print(f"\nFAIL: `{name}` must be invalid in both: extension says {ext}, macro says {mac}.")
            continue
        if ext == mac:
            continue
        failed = True
        print(f"\nFAIL: `{name}` -- the extension says {ext}, the published macro says {mac}.")
        print("      Consumers that vendor their own DuckDB CANNOT load the extension, so the")
        print("      macro is the only conformance they can run. A disagreement means one class")
        print("      of consumer is being told the opposite of the other. Fix whichever is")
        print("      wrong; do not leave them to drift.")
    seen = {r.split("|")[0].strip() for r in rows}
    if not set(MUST_BE_INVALID) <= seen:
        print("\nFAIL: a case with a pinned verdict is missing from the corpus.")
        return 1
    if not failed:
        print(
            f"  {len(CASES)} cases agree, including {sum(1 for n, _ in CASES if n.startswith('reader:'))} "
            f"captured from real reader output rather than hand-built"
        )
        print("OK: the macro consumers copy says what the validator says.")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
