#!/usr/bin/env python3
"""Check that a built SEDSnet library defines every function sedsnet.h declares.

Usage:
    check_symbols.py --header C-Headers/sedsnet.h --lib build/x/libsedsnet.a \
        [-D SEDS_ENABLE_LATEST_VALUE_EGRESS=1 ...] [--only NAME_OR_FILE ...] [--list]

The header's preprocessor conditionals are evaluated for the SEDS_ENABLE_*
macros given with -D (plus SEDS_ENABLE_CRYPTOGRAPHY, which the header
defaults to 1). Only `#if`/`#ifdef`/`#ifndef`/`#elif`/`#else`/`#endif` with
`defined(X)`, `X`, `&&`, `||`, `!` and integer literals are understood, which
is all sedsnet.h uses. `static inline` helpers are skipped (they are defined
in the header itself).

`--only` restricts the check to the given function names (or files holding
one name per line), e.g. one port group's list. `--list` prints the
declared functions and exits. Exit status: 0 when nothing is missing.
"""

import argparse
import os
import re
import subprocess
import sys

IDENT = r"[A-Za-z_][A-Za-z0-9_]*"


def eval_condition(expr, defines):
    """Evaluate a preprocessor condition over `defines` (name -> int)."""
    expr = expr.split("//")[0]
    expr = re.sub(r"/\*.*?\*/", " ", expr)
    expr = re.sub(r"defined\s*\(\s*(" + IDENT + r")\s*\)", lambda m: "1" if m.group(1) in defines else "0", expr)
    expr = re.sub(r"defined\s+(" + IDENT + r")", lambda m: "1" if m.group(1) in defines else "0", expr)
    expr = re.sub(r"\b(" + IDENT + r")\b", lambda m: str(defines.get(m.group(1), 0)), expr)
    expr = expr.replace("&&", " and ").replace("||", " or ")
    expr = re.sub(r"!(?!=)", " not ", expr)
    expr = re.sub(r"\b(\d+)[uUlL]+\b", r"\1", expr)
    return bool(eval(expr, {"__builtins__": {}}, {}))  # noqa: S307 - header-only input


def active_lines(text, defines):
    """Yield the header lines that survive preprocessing (directives dropped)."""
    defines = dict(defines)
    # stack entries: [parent_active, this_branch_active, any_branch_taken]
    stack = []
    active = True
    lines = text.replace("\\\n", " ").splitlines()
    for line in lines:
        s = line.strip()
        m = re.match(r"#\s*(\w+)\s*(.*)", s)
        if m:
            d, rest = m.group(1), m.group(2)
            if d in ("if", "ifdef", "ifndef"):
                if d == "ifdef":
                    cond = rest.split()[0] in defines
                elif d == "ifndef":
                    cond = rest.split()[0] not in defines
                else:
                    cond = eval_condition(rest, defines)
                stack.append([active, active and cond, cond])
                active = active and cond
            elif d == "elif":
                parent, _, taken = stack[-1]
                cond = (not taken) and eval_condition(rest, defines)
                stack[-1] = [parent, parent and cond, taken or cond]
                active = parent and cond
            elif d == "else":
                parent, _, taken = stack[-1]
                stack[-1] = [parent, parent and not taken, True]
                active = parent and not taken
            elif d == "endif":
                parent, _, _ = stack.pop()
                active = parent
            elif d == "define" and active:
                parts = rest.split(None, 1)
                name = parts[0]
                if "(" not in name:
                    value = parts[1].strip() if len(parts) > 1 else "1"
                    try:
                        defines.setdefault(name, int(value.rstrip("uUlL"), 0))
                    except ValueError:
                        defines.setdefault(name, 1)
            continue
        if active:
            yield line


def declared_functions(header, defines):
    text = open(header, encoding="utf-8").read()
    body = "\n".join(active_lines(text, defines))
    body = re.sub(r"/\*.*?\*/", " ", body, flags=re.S)
    body = re.sub(r"//[^\n]*", " ", body)
    names = []
    depth = 0
    stmt = []
    for ch in body:
        if ch == "{":
            if depth == 0:
                s = "".join(stmt)
                stmt = []
                if re.search(r"\bstatic\b", s):
                    pass  # static inline definition: skip its body
            depth += 1
            continue
        if ch == "}":
            depth -= 1
            continue
        if depth > 0:
            continue
        if ch == ";":
            s = " ".join("".join(stmt).split())
            stmt = []
            if s.startswith("typedef") or re.search(r"\bstatic\b", s) or s.startswith("extern \"C\""):
                continue
            m = re.search(r"(" + IDENT + r")\s*\([^()]*(\([^()]*\)[^()]*)*\)\s*$", s)
            if m and not re.search(r"\(\s*\*", s.split(m.group(1))[0] + m.group(1)):
                names.append(m.group(1))
            continue
        stmt.append(ch)
    seen = set()
    out = []
    for n in names:
        if n not in seen:
            seen.add(n)
            out.append(n)
    return out


def defined_symbols(lib):
    out = subprocess.run(["nm", "-g", "--defined-only", lib], capture_output=True, text=True)
    if out.returncode != 0:  # BSD nm without --defined-only
        out = subprocess.run(["nm", "-g", lib], capture_output=True, text=True, check=True)
    syms = set()
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] in ("T", "t", "D", "S", "W"):
            name = parts[-1]
            syms.add(name)
            if name.startswith("_"):
                syms.add(name[1:])
    return syms


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--header", required=True)
    ap.add_argument("--lib")
    ap.add_argument("-D", dest="defines", action="append", default=[])
    ap.add_argument("--only", action="append", default=[])
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    defines = {"__STDC__": 1}
    for d in args.defines:
        name, _, value = d.partition("=")
        defines[name] = int(value or "1", 0)

    names = declared_functions(args.header, defines)
    if args.only:
        wanted = set()
        for item in args.only:
            if os.path.isfile(item):
                wanted.update(l.strip() for l in open(item, encoding="utf-8") if l.strip())
            else:
                wanted.add(item)
        unknown = sorted(wanted - set(names))
        for n in unknown:
            print(f"not declared by the header (for these defines): {n}")
        names = [n for n in names if n in wanted]

    if args.list:
        print("\n".join(names))
        return 0
    if not args.lib:
        ap.error("--lib is required unless --list is given")

    syms = defined_symbols(args.lib)
    missing = [n for n in names if n not in syms]
    for n in missing:
        print(f"missing: {n}")
    print(f"{len(names) - len(missing)}/{len(names)} declared functions defined")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
