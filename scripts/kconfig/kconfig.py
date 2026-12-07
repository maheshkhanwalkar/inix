#!/usr/bin/env python3
"""
kconfig.py - a small configuration system for Inix.

This implements a compact subset of the Linux "Kconfig" language, enough to
describe which features of the OS get built.  It deliberately stays small
(no tristate, no modules) so it can be read in one sitting.

Supported syntax
----------------
    mainmenu "Title"
    source "path/to/Kconfig"          # relative to the source tree root
    menu "Title" / endmenu            # may carry 'depends on'
    if EXPR / endif                   # adds EXPR to the dependencies of its body
    comment "Text"
    choice / endchoice                # exactly one of the bool members is y
    config NAME
        bool|int|hex|string ["prompt"]
        prompt "text"
        default VALUE [if EXPR]       # first default whose condition holds wins
        depends on EXPR
        select NAME [if EXPR]         # force another bool symbol on
        range MIN MAX
        help
          free-form text, indented

Expressions: NAME, NAME = value, NAME != value, !e, e && e, e || e, (e)

Commands (see --help): defconfig, olddefconfig, genheader, savedefconfig,
menuconfig.  The .config file uses the classic "CONFIG_FOO=y" format so that
make(1) can include it directly.
"""

import argparse
import os
import re
import shlex
import sys

PREFIX = "CONFIG_"


# --------------------------------------------------------------------------
# Expressions
# --------------------------------------------------------------------------

class Expr:
    """A parsed dependency expression, evaluated against a Config."""

    def __init__(self, op, a=None, b=None):
        self.op, self.a, self.b = op, a, b

    def eval(self, cfg):
        op = self.op
        if op == "sym":
            return cfg.bool_value(self.a)
        if op == "const":
            return self.a
        if op == "not":
            return not self.a.eval(cfg)
        if op == "and":
            return self.a.eval(cfg) and self.b.eval(cfg)
        if op == "or":
            return self.a.eval(cfg) or self.b.eval(cfg)
        if op in ("eq", "ne"):
            equal = cfg.str_value(self.a) == self.b
            return equal if op == "eq" else not equal
        raise ValueError(op)

    def __str__(self):
        op = self.op
        if op == "sym":
            return self.a
        if op == "const":
            return "y" if self.a else "n"
        if op == "not":
            return "!" + str(self.a)
        if op in ("and", "or"):
            sep = " && " if op == "and" else " || "
            return "(" + str(self.a) + sep + str(self.b) + ")"
        return self.a + (" = " if op == "eq" else " != ") + self.b


TRUE = Expr("const", True)


def expr_and(a, b):
    if a is None or a is TRUE:
        return b
    if b is None or b is TRUE:
        return a
    return Expr("and", a, b)


def parse_expr(text, where):
    """Recursive-descent parser: or > and > unary > primary."""
    tokens = re.findall(r"\|\||&&|!=|[!()=]|\"[^\"]*\"|[A-Za-z0-9_\-.]+", text)
    pos = 0

    def peek():
        return tokens[pos] if pos < len(tokens) else None

    def take():
        nonlocal pos
        pos += 1
        return tokens[pos - 1]

    def primary():
        tok = take() if peek() else None
        if tok is None:
            raise SyntaxError(f"{where}: incomplete expression '{text}'")
        if tok == "(":
            e = or_expr()
            if take() != ")":
                raise SyntaxError(f"{where}: missing ')'")
            return e
        if tok == "!":
            return Expr("not", primary())
        if tok in ("y", "n"):
            return Expr("const", tok == "y")
        if peek() in ("=", "!="):
            op = "eq" if take() == "=" else "ne"
            return Expr(op, tok, take().strip('"'))
        return Expr("sym", tok)

    def and_expr():
        e = primary()
        while peek() == "&&":
            take()
            e = Expr("and", e, primary())
        return e

    def or_expr():
        e = and_expr()
        while peek() == "||":
            take()
            e = Expr("or", e, and_expr())
        return e

    e = or_expr()
    if peek() is not None:
        raise SyntaxError(f"{where}: trailing tokens in '{text}'")
    return e


# --------------------------------------------------------------------------
# Menu tree
# --------------------------------------------------------------------------

class Symbol:
    """A 'config NAME' entry."""

    def __init__(self, name):
        self.name = name
        self.type = None          # bool, int, hex, string
        self.prompt = None        # None => not user-editable
        self.defaults = []        # [(value, cond Expr)]
        self.depends = TRUE
        self.selects = []         # [(name, cond)]
        self.selected_by = []     # [(Symbol, cond)]
        self.range = None
        self.help = ""
        self.choice = None        # owning Choice, if any
        self.user = None          # value from .config / user, as string


class Choice:
    def __init__(self):
        self.prompt = None
        self.default = None
        self.depends = TRUE
        self.members = []
        self.help = ""
        self.user = None          # name of the selected member


class Node:
    """An item in the menu tree: a symbol, choice, menu or comment."""

    def __init__(self, kind, item=None, title=None, depends=TRUE):
        self.kind = kind          # 'menu', 'config', 'choice', 'comment'
        self.item = item
        self.title = title
        self.depends = depends
        self.children = []


class Config:
    def __init__(self, root_file, srctree="."):
        self.srctree = srctree
        self.syms = {}
        self.choices = []
        self.title = "Configuration"
        self.top = Node("menu", title=self.title)
        self._parse_file(root_file, self.top, TRUE)
        self._link()

    # ---------------------------------------------------------------- parsing

    def _parse_file(self, path, parent, deps):
        full = os.path.join(self.srctree, path)
        with open(full) as f:
            lines = f.read().split("\n")
        self._parse_lines(lines, full, parent, deps)

    def _parse_lines(self, lines, fname, parent, deps):
        # Stack of (node, dependency) for nested menu/if/choice blocks.
        stack = [(parent, deps, "file")]
        cur = None                 # Symbol or Choice receiving attributes
        i = 0
        while i < len(lines):
            raw = lines[i]
            where = f"{fname}:{i + 1}"
            i += 1
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            words = shlex.split(line, comments=True)
            if not words:
                continue
            kw = words[0]
            node, ndeps, _ = stack[-1]

            if kw == "help":
                if cur is None:
                    raise SyntaxError(f"{where}: help outside of an entry")
                cur.help, i = self._read_help(lines, i, raw)
            elif kw == "mainmenu":
                self.title = self.top.title = words[1]
            elif kw == "source":
                self._parse_file(words[1], node, ndeps)
                cur = None
            elif kw == "menu":
                m = Node("menu", title=words[1], depends=ndeps)
                node.children.append(m)
                stack.append((m, ndeps, "menu"))
                cur = m
            elif kw == "if":
                cond = expr_and(ndeps, parse_expr(line[2:], where))
                stack.append((node, cond, "if"))
                cur = None
            elif kw in ("endmenu", "endif", "endchoice"):
                expect = kw[3:]
                if stack[-1][2] != expect:
                    raise SyntaxError(f"{where}: unexpected {kw}")
                stack.pop()
                cur = None
            elif kw == "comment":
                node.children.append(Node("comment", title=words[1], depends=ndeps))
                cur = None
            elif kw == "choice":
                ch = Choice()
                ch.depends = ndeps
                self.choices.append(ch)
                n = Node("choice", ch, depends=ndeps)
                node.children.append(n)
                stack.append((n, ndeps, "choice"))
                cur = ch
            elif kw in ("config", "menuconfig"):
                sym = self.syms.setdefault(words[1], Symbol(words[1]))
                sym.depends = ndeps
                n = Node("config", sym, depends=ndeps)
                node.children.append(n)
                if stack[-1][2] == "choice":
                    sym.choice = node.item
                    node.item.members.append(sym)
                cur = sym
            elif kw in ("bool", "int", "hex", "string"):
                cur.type = kw
                if len(words) > 1:
                    cur.prompt = words[1]
            elif kw == "prompt":
                cur.prompt = words[1]
            elif kw == "default":
                val, cond = self._value_and_cond(line[len("default"):], where)
                if isinstance(cur, Choice):
                    cur.default = val
                else:
                    cur.defaults.append((val, cond))
            elif kw == "depends":
                e = parse_expr(line.split("on", 1)[1], where)
                cur.depends = expr_and(cur.depends, e)
                if isinstance(cur, Node):
                    # A menu's dependency applies to everything inside it.
                    stack[-1] = (cur, cur.depends, "menu")
            elif kw == "select":
                name, cond = self._value_and_cond(line[len("select"):], where)
                cur.selects.append((name, cond))
            elif kw == "range":
                cur.range = (words[1], words[2])
            else:
                raise SyntaxError(f"{where}: unknown keyword '{kw}'")

        if len(stack) != 1:
            raise SyntaxError(f"{fname}: unterminated {stack[-1][2]} block")

    @staticmethod
    def _value_and_cond(text, where):
        """Split 'VALUE [if EXPR]' into (value, Expr)."""
        m = re.match(r'\s*("[^"]*"|\S+)\s*(?:if\s+(.*))?$', text)
        if not m:
            raise SyntaxError(f"{where}: bad value '{text}'")
        val = m.group(1)
        if val.startswith('"'):
            val = val[1:-1]
        cond = parse_expr(m.group(2), where) if m.group(2) else TRUE
        return val, cond

    @staticmethod
    def _read_help(lines, i, help_line):
        """Collect the indented help block that follows a 'help' line."""
        base = len(help_line) - len(help_line.lstrip())
        text, indent = [], None
        while i < len(lines):
            line = lines[i].expandtabs(8)
            if line.strip():
                cur = len(line) - len(line.lstrip())
                if cur <= base:
                    break
                indent = cur if indent is None else min(indent, cur)
            text.append(line)
            i += 1
        text = [ln[indent:] if indent else ln.strip() for ln in text]
        return "\n".join(text).strip("\n"), i

    def _link(self):
        for sym in self.syms.values():
            if sym.type is None:
                raise SyntaxError(f"symbol {sym.name} has no type")
            for name, cond in sym.selects:
                if name not in self.syms:
                    raise SyntaxError(f"{sym.name} selects unknown {name}")
                self.syms[name].selected_by.append((sym, cond))

    # ------------------------------------------------------------- evaluation

    def visible(self, sym):
        return sym.depends.eval(self)

    def bool_value(self, name):
        sym = self.syms.get(name)
        return sym is not None and self.value(sym) == "y"

    def str_value(self, name):
        sym = self.syms.get(name)
        return self.value(sym) if sym else ""

    def choice_selection(self, ch):
        """The member symbol that is currently y for this choice."""
        vis = [m for m in ch.members if self.visible(m)]
        for name in (ch.user, ch.default):
            for m in vis:
                if m.name == name:
                    return m
        return vis[0] if vis else None

    def value(self, sym):
        """Current value of a symbol as a string ('y'/'n' for bools)."""
        if sym.type == "bool":
            if any(s.type == "bool" and self.value(s) == "y" and c.eval(self)
                   for s, c in sym.selected_by):
                return "y"
            if not self.visible(sym):
                return "n"
            if sym.choice is not None:
                if not sym.choice.depends.eval(self):
                    return "n"
                return "y" if self.choice_selection(sym.choice) is sym else "n"
            if sym.prompt and sym.user in ("y", "n"):
                return sym.user
            return self._default(sym, "n")
        if sym.prompt and sym.user is not None:
            return sym.user
        return self._default(sym, "0" if sym.type in ("int", "hex") else "")

    def _default(self, sym, fallback):
        for val, cond in sym.defaults:
            if cond.eval(self):
                # A default may name another symbol ("default FOO").
                if val in self.syms and val != sym.name:
                    return self.value(self.syms[val])
                return val
        return fallback

    def set_value(self, sym, val):
        """Set a user value, validating it.  Returns an error string or None."""
        if sym.type == "bool":
            if val not in ("y", "n"):
                return "bool must be y or n"
            if sym.choice is not None:
                if val == "y":
                    sym.choice.user = sym.name
                return None
        elif sym.type in ("int", "hex"):
            try:
                num = int(val, 0)
            except ValueError:
                return f"'{val}' is not a number"
            if sym.range:
                lo, hi = (int(self._resolve(x), 0) for x in sym.range)
                if not lo <= num <= hi:
                    return f"value must be in range {lo}..{hi}"
            val = hex(num) if sym.type == "hex" else str(num)
        sym.user = val
        return None

    def _resolve(self, x):
        return self.value(self.syms[x]) if x in self.syms else x

    # --------------------------------------------------------------- file I/O

    def load(self, path):
        if not os.path.exists(path):
            return False
        with open(path) as f:
            for line in f:
                line = line.strip()
                m = re.match(r"# " + PREFIX + r"(\w+) is not set", line)
                if m:
                    name, val = m.group(1), "n"
                else:
                    m = re.match(PREFIX + r"(\w+)=(.*)", line)
                    if not m:
                        continue
                    name, val = m.group(1), m.group(2)
                    if val.startswith('"'):
                        val = val[1:-1].replace('\\"', '"').replace("\\\\", "\\")
                sym = self.syms.get(name)
                if sym is None:
                    continue           # option was removed; silently drop it
                if sym.choice is not None:
                    if val == "y":
                        sym.choice.user = name
                elif sym.prompt:
                    sym.user = val
        return True

    def _emit(self):
        """Yield (symbol, value) for every symbol that should be written."""
        for sym in sorted(self.syms.values(), key=lambda s: s.name):
            if sym.type != "bool" and not self.visible(sym):
                continue
            yield sym, self.value(sym)

    def write_config(self, path):
        out = ["# Automatically generated by scripts/kconfig; do not edit.",
               f"# {self.title}", ""]
        for sym, val in self._emit():
            if sym.type == "bool":
                out.append(f"{PREFIX}{sym.name}=y" if val == "y"
                           else f"# {PREFIX}{sym.name} is not set")
            elif sym.type == "string":
                esc = val.replace("\\", "\\\\").replace('"', '\\"')
                out.append(f'{PREFIX}{sym.name}="{esc}"')
            else:
                out.append(f"{PREFIX}{sym.name}={val}")
        _write_if_changed(path, "\n".join(out) + "\n")

    def write_header(self, path):
        out = ["/* Automatically generated by scripts/kconfig; do not edit. */",
               "#ifndef GENERATED_CONFIG_H", "#define GENERATED_CONFIG_H", ""]
        for sym, val in self._emit():
            if sym.type == "bool":
                if val == "y":
                    out.append(f"#define {PREFIX}{sym.name} 1")
            elif sym.type == "string":
                esc = val.replace("\\", "\\\\").replace('"', '\\"')
                out.append(f'#define {PREFIX}{sym.name} "{esc}"')
            else:
                out.append(f"#define {PREFIX}{sym.name} {val}")
        out += ["", "#endif", ""]
        _write_if_changed(path, "\n".join(out))

    def write_defconfig(self, path):
        """Write only the values that differ from their defaults."""
        out = []
        for sym, val in self._emit():
            saved = sym.user
            if sym.choice is not None:
                ch = sym.choice
                saved_ch, ch.user = ch.user, None
                default = self.value(sym)
                ch.user = saved_ch
            else:
                sym.user = None
                default = self.value(sym)
                sym.user = saved
            if val != default:
                if sym.type == "bool":
                    out.append(f"{PREFIX}{sym.name}=y" if val == "y"
                               else f"# {PREFIX}{sym.name} is not set")
                elif sym.type == "string":
                    out.append(f'{PREFIX}{sym.name}="{val}"')
                else:
                    out.append(f"{PREFIX}{sym.name}={val}")
        _write_if_changed(path, "\n".join(out) + ("\n" if out else ""))


def _write_if_changed(path, text):
    """Only touch the file when its content changes, to keep make happy."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


# --------------------------------------------------------------------------
# Command line
# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description="Inix configuration tool")
    ap.add_argument("--kconfig", default="Kconfig", help="root Kconfig file")
    ap.add_argument("--config", default=os.environ.get("KCONFIG_CONFIG", ".config"))
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("defconfig", help="write a config with default values")
    p.add_argument("file", nargs="?", help="optional defconfig to start from")
    sub.add_parser("olddefconfig", help="update .config, new options get defaults")
    p = sub.add_parser("genheader", help="generate a C header from .config")
    p.add_argument("header")
    p = sub.add_parser("savedefconfig", help="write a minimal defconfig")
    p.add_argument("file")
    sub.add_parser("menuconfig", help="interactive text-mode configuration")
    args = ap.parse_args()

    try:
        cfg = Config(args.kconfig)
    except (SyntaxError, OSError) as e:
        sys.exit(f"kconfig: {e}")

    if args.cmd == "defconfig":
        if args.file and not cfg.load(args.file):
            sys.exit(f"kconfig: cannot read {args.file}")
        cfg.write_config(args.config)
        print(f"kconfig: wrote {args.config}")
    elif args.cmd == "olddefconfig":
        cfg.load(args.config)
        cfg.write_config(args.config)
    elif args.cmd == "genheader":
        if not cfg.load(args.config):
            sys.exit(f"kconfig: {args.config} missing; run 'make defconfig'")
        cfg.write_header(args.header)
    elif args.cmd == "savedefconfig":
        cfg.load(args.config)
        cfg.write_defconfig(args.file)
    elif args.cmd == "menuconfig":
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import menuconfig
        cfg.load(args.config)
        if menuconfig.run(cfg):
            cfg.write_config(args.config)
            print(f"kconfig: wrote {args.config}")


if __name__ == "__main__":
    main()
