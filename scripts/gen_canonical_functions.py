#!/usr/bin/env python3
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is distributed in the hope that it will be useful,  but
# WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
# the GNU General Public License, version 2.0, for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation, Inc.,
# 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA

"""Writes libs/mariadblanguageserver/src/canonical_functions.inc.

A one-shot tool like scripts/gen_builtin_functions.py: run it by hand against
the MariaDB server checkout at the parser's pin, commit the output, and never
from the build.

    scripts/gen_canonical_functions.py ../mariadb-server-lsp

The canonical keys (docs/plans/canonical-keys.md) need to know which item a
call of a native function builds, because the server stores the call under
that item's own name: INSTR(b, 'x') is stored as locate('x', b), LENGTH(b) as
octet_length(b).  Two calls mean the same when they build the same item class
from the same arguments in the same places.

For every name of the Native_func_registry arrays (sql/item_create.cc,
sql/item_geofunc.cc, plugin/versioning) and of the plugins' function
descriptors (plugin/*/plugin.cc), this reads the builder class's create
method (create_builder, create_1_arg .. create_3_arg, create_native) and
takes the item it returns: `new (thd->mem_root) Item_x(thd, <args>)` where
every argument is one of the call's own arguments, or `*item_list` for all
of them in order.  A create_native that switches on the argument count gives
one entry per count.  Anything else (an argument wrapped in another item, a
builder that picks its class at run time) gives no entry: a call of that
function has no key.

The item class's func_name() (from sql/item*.h and the plugins' headers,
inherited where a class does not override it) is written next to the class
for the reader; the key uses the class.
"""

import glob
import os
import re
import subprocess
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "libs",
                   "mariadblanguageserver", "src", "canonical_functions.inc")


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def block_at(text, i):
    """The text of the brace block that starts at or after `i`, braces
    included, and the index after it."""
    i = text.index("{", i)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1], j + 1
    raise ValueError("unbalanced braces")


def call_args(text, i):
    """The comma-separated top-level arguments of the call whose '(' is at
    text[i]."""
    depth = 0
    args, cur = [], ""
    for j in range(i, len(text)):
        c = text[j]
        if c == "(":
            depth += 1
            if depth == 1:
                continue
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append(cur.strip())
                return args
        if c == "," and depth == 1:
            args.append(cur.strip())
            cur = ""
        else:
            cur += c
    raise ValueError("unbalanced parentheses")


NEW_ITEM = re.compile(r"new\s*\(\s*thd->mem_root\s*\)\s*(Item_\w+)\s*\(")


def items_built(body):
    """[(class, [args])] for every `new (thd->mem_root) Item_x(...)` in
    `body`."""
    out = []
    for m in NEW_ITEM.finditer(body):
        out.append((m.group(1), call_args(body, m.end() - 1)))
    return out


class Builders:
    """Builder classes: parent and create methods, from every file read."""

    def __init__(self):
        self.parent = {}
        self.methods = {}  # (class, method) -> body

    def add_file(self, text):
        text = strip_comments(text)
        for m in re.finditer(r"\bclass\s+(Create_\w+)\s*(?:final\s*)?:\s*public\s+([\w:<>]+)", text):
            self.parent[m.group(1)] = m.group(2)
            body, _ = block_at(text, m.end())
            for mm in re.finditer(r"\b(create_builder|create_1_arg|create_2_arg|create_3_arg|"
                                  r"create_native)\s*\([^)]*\)\s*(?:override\s*)?(?:final\s*)?\{",
                                  body):
                b, _ = block_at(body, mm.end() - 1)
                self.methods[(m.group(1), mm.group(1))] = b
        for m in re.finditer(r"\b(Create_\w+)::(create_builder|create_1_arg|create_2_arg|"
                             r"create_3_arg|create_native)\s*\([^)]*\)\s*\{", text):
            b, _ = block_at(text, m.end() - 1)
            self.methods[(m.group(1), m.group(2))] = b

    def method(self, cls, name):
        seen = set()
        while cls and cls not in seen:
            seen.add(cls)
            if (cls, name) in self.methods:
                return self.methods[(cls, name)]
            cls = self.parent.get(cls)
        return None

    def kind(self, cls):
        seen = set()
        while cls and cls not in seen:
            seen.add(cls)
            for k, n in (("Create_func_arg0", 0), ("Create_func_arg1", 1),
                         ("Create_func_arg2", 2), ("Create_func_arg3", 3),
                         ("Create_native_func", -1)):
                if cls == k:
                    return n
            cls = self.parent.get(cls)
        return None


def fixed_entry(body, arity):
    """(class, permutation) of a create_N_arg / create_builder body, or None."""
    built = items_built(body)
    if len(built) != 1:
        return None
    cls, args = built[0]
    if not args or args[0] != "thd":
        return None
    perm = []
    for a in args[1:]:
        m = re.fullmatch(r"arg([1-3])", a)
        if not m or int(m.group(1)) > arity:
            return None
        perm.append(int(m.group(1)) - 1)
    if sorted(perm) != list(range(arity)):
        return None
    return cls, perm


def native_entries(body):
    """{arity or -1: (class, permutation)} of a create_native body."""
    built = items_built(body)
    if not built:
        return {}
    # One item from the whole list.
    if len(built) == 1 and built[0][1][1:] == ["*item_list"]:
        return {-1: (built[0][0], None)}
    out = {}
    for m in re.finditer(r"\bcase\s+(\d+)\s*:", body):
        n = int(m.group(1))
        nxt = re.compile(r"\bcase\s+\d+\s*:|\bdefault\s*:").search(body, m.end())
        part = body[m.end():nxt.start() if nxt else len(body)]
        pops = re.findall(r"(\w+)\s*=\s*item_list->pop\(\)", part)
        items = items_built(part)
        if len(items) != 1 or len(pops) != n:
            continue
        cls, args = items[0]
        if not args or args[0] != "thd":
            continue
        perm = []
        for a in args[1:]:
            if a not in pops:
                perm = None
                break
            perm.append(pops.index(a))
        if perm is None or sorted(perm) != list(range(n)):
            continue
        out[n] = (cls, perm)
    return out


def registry(text, start):
    """[(name, builder)] of the registry array starting at `start`."""
    i = text.index(start)
    j = text.index("};", i)
    return re.findall(r'STRING_WITH_LEN\("([A-Z0-9_]+)"\)\s*\}\s*,\s*(?:GEOM_)?BUILDER\((\w+)\)', text[i:j])


def func_names(paths):
    """{item class: func_name()} with inheritance."""
    parent, own = {}, {}
    for p in paths:
        text = strip_comments(read(p))
        for m in re.finditer(r"\bclass\s+(Item_\w+)\s*(?:final\s*)?:\s*public\s+([\w:<>]+)", text):
            cls = m.group(1)
            parent[cls] = re.sub(r".*::", "", re.sub(r"<.*", "", m.group(2)))
            try:
                body, _ = block_at(text, m.end())
            except ValueError:
                continue
            # Only the class's own members, not those of nested classes.
            fm = re.search(r"func_name_cstring\s*\(\s*\)\s*const\s*(?:override)?\s*(?:final)?\s*\{"
                           r"[^{}]*?(?:\{\s*STRING_WITH_LEN\(\"([^\"]*)\"\)\s*\}|"
                           r"return\s+\{\s*STRING_WITH_LEN\(\"([^\"]*)\"\)\s*\}|"
                           r"\"([^\"]*)\")", body)
            if fm:
                own[cls] = fm.group(1) or fm.group(2) or fm.group(3)

    def name(cls):
        seen = set()
        while cls and cls not in seen:
            seen.add(cls)
            if cls in own:
                return own[cls]
            cls = parent.get(cls)
        return ""
    return name


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: gen_canonical_functions.py MARIADB_SERVER_CHECKOUT")
    src = sys.argv[1]
    try:
        commit = subprocess.run(["git", "-C", src, "rev-parse", "--short=8", "HEAD"],
                                capture_output=True, text=True, check=False).stdout.strip()
    except OSError:  # no git
        commit = ""
    commit = commit or "(unknown commit)"

    builders = Builders()
    cc_files = (glob.glob(os.path.join(src, "sql", "*.cc")) +
                glob.glob(os.path.join(src, "plugin", "*", "*.cc")))
    for p in cc_files:
        text = read(p)
        if "Create_" in text:
            builders.add_file(text)

    names = []  # (name, builder)
    create = read(os.path.join(src, "sql", "item_create.cc"))
    names += registry(create, "Native_func_registry func_array[]")
    geo = read(os.path.join(src, "sql", "item_geofunc.cc"))
    names += registry(geo, "Native_func_registry func_array_geom[]")
    vers = os.path.join(src, "plugin", "versioning", "versioning.cc")
    if os.path.exists(vers):
        names += registry(read(vers), "Native_func_registry func_array_vers[]")
    for p in glob.glob(os.path.join(src, "plugin", "*", "plugin.cc")):
        for m in re.finditer(r"plugin_descriptor_function_(\w+)\s*\(\s*(?:BUILDER\((\w+)\)|"
                             r"&(\w+)::s_singleton)", read(p)):
            names.append((m.group(1).upper(), m.group(2) or m.group(3)))

    headers = (glob.glob(os.path.join(src, "sql", "item*.h")) +
               glob.glob(os.path.join(src, "plugin", "*", "*.h")))
    func_name = func_names(headers)

    entries = []
    missing = []
    for name, builder in sorted(set(names)):
        kind = builders.kind(builder)
        found = {}
        if kind is not None and kind >= 0:
            method = "create_builder" if kind == 0 else "create_%d_arg" % kind
            body = builders.method(builder, method)
            e = fixed_entry(body, kind) if body else None
            if e:
                found[kind] = e
        elif kind == -1:
            body = builders.method(builder, "create_native")
            if body:
                found = native_entries(body)
        if not found:
            missing.append(name)
        for arity, (cls, perm) in sorted(found.items()):
            entries.append((name, arity, cls, func_name(cls), perm))

    lines = [
        "// Generated by scripts/gen_canonical_functions.py from MariaDB server %s:" % commit,
        "// the native functions of sql/item_create.cc, sql/item_geofunc.cc and the",
        "// plugins, with the item class each call builds.  Do not edit; run the",
        "// script again.",
        "//",
        "// CF(name, argument count or -1 for any, item class, its func_name(),",
        "//    the call's argument at each of the item's places, \"\" for in order)",
        "// NF(name): a native function whose builder this script cannot read; its",
        "//    calls are keyed by the name they are written with.",
    ]
    for name, arity, cls, fname, perm in entries:
        p = "" if perm is None or perm == list(range(len(perm))) else ",".join(map(str, perm))
        lines.append('CF("%s", %d, "%s", "%s", "%s")' % (name, arity, cls, fname, p))
    for name in missing:
        lines.append('NF("%s")' % name)
    with open(OUT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("%d entries, %d functions without one" % (len(entries), len(missing)))


if __name__ == "__main__":
    main()
