#!/usr/bin/env python3
"""Generate docs/TEST_PARITY.md: every upstream #[test] -> its C++ port.

Usage: python3 docs/test_parity/generate.py <upstream checkout at 6b8f12a> [<repo root> [<output>]]

Matches each upstream test fn to the C++ test named after it in CamelCase
(preferring files whose `// Port of upstream <path>` names its file), then
to a `// Not ported: <fn> -- <reason>` comment, then to manual.json, and
prints any test left unmapped.
"""
import collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
UP = sys.argv[1]
CPP = sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(os.path.dirname(HERE))
OUT = sys.argv[3] if len(sys.argv) > 3 else os.path.join(CPP, 'docs', 'TEST_PARITY.md')
MANUAL = json.load(open(os.path.join(HERE, 'manual.json')))


def norm(n):
    return n.lower().replace('_', '')


# ---- upstream tests
ups = []
for root, dirs, files in os.walk(UP):
    dirs[:] = [d for d in dirs if d not in ('target', '.git', 'venv', 'dist', '__pycache__')]
    for f in files:
        if not f.endswith('.rs'):
            continue
        p = os.path.join(root, f)
        rel = os.path.relpath(p, UP)
        lines = open(p, errors='ignore').read().split('\n')
        for i, l in enumerate(lines):
            if re.match(r'\s*#\[test\]', l):
                attrs = []
                for j in range(i + 1, min(i + 12, len(lines))):
                    m = re.match(r'\s*(pub\s+)?(async\s+)?fn\s+(\w+)', lines[j])
                    if m:
                        ups.append({'file': rel, 'name': m.group(3),
                                    'ignore': any(a.startswith('#[ignore') for a in attrs)})
                        break
                    attrs.append(lines[j].strip())

# ---- C++ tests and "Not ported" notes
cpp_tests = collections.defaultdict(list)   # norm name -> [(file, label)]
file_tests = {}                             # file -> [(norm, label)]
file_text = {}
notes = {}                                  # upstream fn name -> (file, reason)
for p in sorted(glob.glob(CPP + '/tests/**/*.[ch]pp', recursive=True) + glob.glob(CPP + '/tests/**/*.c', recursive=True)):
    rel = os.path.relpath(p, CPP)
    if '/data/' in rel:
        continue
    t = open(p, errors='ignore').read()
    file_text[rel] = t
    lst = []
    for m in re.finditer(r'\bTEST(?:_F|_P)?\(\s*(\w+)\s*,\s*(\w+)\s*\)', t):
        n = m.group(2)
        base = n[9:] if n.startswith('DISABLED_') else n
        lab = f'{rel}:{m.group(1)}.{n}'
        cpp_tests[norm(base)].append((rel, lab))
        lst.append((norm(base), lab))
    file_tests[rel] = lst
    # "// Not ported: fn_name -- reason" possibly continued on following // lines
    for m in re.finditer(r'//\s*Not ported:\s*`?(\w+)`?\s*(?:\((.*?)\)|[-—:–]+\s*)?([^\n]*(?:\n\s*//(?!\s*Not ported)[^\n]*)*)', t):
        name = m.group(1)
        reason = ' '.join([(m.group(2) or ''), re.sub(r'\n\s*//\s*', ' ', m.group(3) or '')]).strip()
        reason = re.sub(r'\s*//\s*', ' ', reason)
        reason = re.sub(r'^\S+\.rs\s+--\s*', '', reason)
        reason = re.sub(r'^[\s\-—–:]+', '', reason).strip()
        notes.setdefault(name, (rel, reason))


def refs_upstream(rel, upfile):
    t = file_text[rel]
    base = os.path.basename(upfile)
    parent = upfile.split('/')[-2] if '/' in upfile else ''
    return upfile in t or (parent + '/' + base) in t


used = set()
rows = []
for u in ups:
    key = norm(u['name'])
    status, where = None, None
    if u['file'] + '::' + u['name'] in MANUAL:
        status, where = 'manual', MANUAL[u['file'] + '::' + u['name']]
    if status is None and key in cpp_tests:
        cands = cpp_tests[key]
        pref = [c for c in cands if refs_upstream(c[0], u['file'])]
        pick = pref or cands
        status, where = 'ported', ', '.join(sorted(set(l for _, l in pick)))
        used.update(l for _, l in pick)
    if status is None and u['name'] in notes:
        f, r = notes[u['name']]
        status, where = 'not ported', r or f'see {f}'
    if status is None:
        for rel, lst in file_tests.items():
            if not refs_upstream(rel, u['file']):
                continue
            for n, lab in lst:
                if lab not in used and len(n) >= 10 and (key.endswith(n) or n in key or key in n):
                    status, where = 'ported', lab
                    used.add(lab)
                    break
            if status:
                break
    if status is None:
        status, where = 'UNMAPPED', ''
    u['status'], u['where'] = status, where
    rows.append(u)

c = collections.Counter(r['status'] for r in rows)
print(dict(c), 'total', len(rows), file=sys.stderr)
for r in rows:
    if r['status'] == 'UNMAPPED':
        print('UNMAPPED', r['file'], r['name'], file=sys.stderr)

if OUT:
    by_file = collections.defaultdict(list)
    for r in rows:
        by_file[r['file']].append(r)
    ported = sum(1 for r in rows if r['status'] in ('ported',) or (r['status'] == 'manual' and not r['where'].startswith('not ported')))
    out = open(OUT, 'w')
    out.write(open(os.path.join(HERE, 'header.md')).read()
              .replace('@TOTAL@', str(len(rows))).replace('@PORTED@', str(ported))
              .replace('@NOT@', str(len(rows) - ported)))
    for f in sorted(by_file):
        out.write(f'\n### `{f}`\n\n| upstream test | C++ port |\n| --- | --- |\n')
        for r in by_file[f]:
            name = r['name']
            if r['status'] == 'ported':
                w = '<br>'.join(f'`{x.strip()}`' for x in r['where'].split(', '))
            elif r['status'] == 'manual':
                w = r['where']
            elif r['status'] == 'not ported':
                w = 'not ported: ' + r['where'].replace('|', '\\|')
            else:
                w = '**unmapped**'
            out.write(f'| `{name}`' + (' (`#[ignore]`)' if r['ignore'] else '') + f' | {w} |\n')
    tail = os.path.join(HERE, 'footer.md')
    if os.path.exists(tail):
        out.write('\n' + open(tail).read())
