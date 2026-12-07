"""
menuconfig.py - curses front-end for kconfig.py.

Keys:
    Up/Down, j/k, PgUp/PgDn   move
    Enter / Right / l         enter a menu, edit a value, open a choice
    Space                     toggle a bool option
    y / n                     set a bool option
    ? / h                     show help for the highlighted entry
    Left / Esc / Backspace    leave the current menu
    s                         save
    q                         quit (asks to save if there are changes)
"""

import curses
import textwrap


class MenuConfig:
    def __init__(self, cfg, scr):
        self.cfg = cfg
        self.scr = scr
        self.path = [cfg.top]      # stack of menu/choice nodes
        self.sel = [0]             # selected row per stack level
        self.top = [0]             # first visible row per stack level
        self.dirty = False
        self.saved = False
        self.status = ""

    # -------------------------------------------------------------- helpers

    def visible_nodes(self, menu):
        """Children of a menu that should be shown, flattening hidden ones."""
        out = []
        for n in menu.children:
            if not n.depends.eval(self.cfg):
                continue
            if n.kind == "config":
                sym = n.item
                if not sym.prompt or not self.cfg.visible(sym):
                    continue
            if n.kind == "choice" and not n.item.depends.eval(self.cfg):
                continue
            out.append(n)
        return out

    def label(self, n):
        cfg = self.cfg
        if n.kind == "menu":
            return f"    {n.title}  --->"
        if n.kind == "comment":
            return f"    *** {n.title} ***"
        if n.kind == "choice":
            cur = cfg.choice_selection(n.item)
            name = cur.prompt if cur else "none"
            return f"    {n.item.prompt} ({name})  --->"
        sym = n.item
        val = cfg.value(sym)
        if sym.choice is not None:
            return f"({'X' if val == 'y' else ' '}) {sym.prompt}"
        if sym.type == "bool":
            forced = any(s.type == "bool" and cfg.value(s) == "y" and c.eval(cfg)
                         for s, c in sym.selected_by)
            mark = "-*-" if forced else ("[*]" if val == "y" else "[ ]")
            return f"{mark} {sym.prompt}"
        if sym.type == "string":
            return f'("{val}") {sym.prompt}'
        return f"({val}) {sym.prompt}"

    def box(self, title, lines, height=None):
        """Draw a centred box and return the window."""
        h, w = self.scr.getmaxyx()
        bw = min(w - 4, max(40, max((len(x) for x in lines), default=0) + 4,
                            len(title) + 6))
        bh = min(h - 2, height or len(lines) + 4)
        win = curses.newwin(bh, bw, (h - bh) // 2, (w - bw) // 2)
        win.keypad(True)
        win.bkgd(" ", curses.color_pair(2))
        win.box()
        win.addnstr(0, 2, f" {title} ", bw - 4, curses.A_BOLD)
        for i, ln in enumerate(lines[: bh - 4]):
            win.addnstr(i + 1, 2, ln, bw - 4)
        return win

    def message(self, title, text):
        lines = []
        width = min(72, self.scr.getmaxyx()[1] - 8)
        for para in text.split("\n"):
            lines += textwrap.wrap(para, width) or [""]
        lines.append("")
        lines.append("< press any key >")
        win = self.box(title, lines, len(lines) + 2)
        win.refresh()
        win.getch()

    def ask(self, question):
        win = self.box("Question", [question, "", "(y/n)"])
        win.refresh()
        while True:
            c = win.getch()
            if c in (ord("y"), ord("Y")):
                return True
            if c in (ord("n"), ord("N"), 27):
                return False

    def input(self, title, value):
        """A minimal one-line editor.  Returns the new value or None."""
        win = self.box(title, ["", "", "Enter: accept   Esc: cancel"])
        buf = list(value)
        curses.curs_set(1)
        try:
            while True:
                w = win.getmaxyx()[1] - 4
                shown = "".join(buf)[-(w - 1):]
                win.addnstr(1, 2, shown.ljust(w), w, curses.A_REVERSE)
                win.move(1, 2 + len(shown))
                win.refresh()
                c = win.get_wch()
                if c in ("\n", "\r", curses.KEY_ENTER):
                    return "".join(buf)
                if c == "\x1b":
                    return None
                if c in (curses.KEY_BACKSPACE, "\x7f", "\b"):
                    if buf:
                        buf.pop()
                elif isinstance(c, str) and c.isprintable():
                    buf.append(c)
        finally:
            curses.curs_set(0)

    # --------------------------------------------------------------- actions

    def set_bool(self, sym, val):
        if sym.choice is not None:
            val = "y"
        err = self.cfg.set_value(sym, val)
        if err:
            self.status = err
        else:
            self.dirty = True

    def activate(self, n):
        if n.kind in ("menu", "choice"):
            self.path.append(n)
            self.sel.append(0)
            self.top.append(0)
            return
        if n.kind != "config":
            return
        sym = n.item
        if sym.type == "bool":
            if sym.choice is not None:
                self.set_bool(sym, "y")
                self.leave()
            else:
                self.set_bool(sym, "n" if self.cfg.value(sym) == "y" else "y")
            return
        new = self.input(sym.prompt, self.cfg.value(sym))
        if new is not None:
            err = self.cfg.set_value(sym, new)
            if err:
                self.message("Error", err)
            else:
                self.dirty = True

    def leave(self):
        if len(self.path) > 1:
            self.path.pop()
            self.sel.pop()
            self.top.pop()
            return True
        return False

    def help(self, n):
        if n.kind == "config":
            sym = n.item
            text = sym.help or "There is no help available for this option."
            info = f"\n\nSymbol: CONFIG_{sym.name} [{sym.type}]"
            if sym.depends.op != "const":
                info += f"\nDepends on: {sym.depends}"
            if sym.selected_by:
                info += "\nSelected by: " + ", ".join(s.name for s, _ in sym.selected_by)
            self.message(sym.prompt, text + info)
        elif n.kind == "choice":
            self.message(n.item.prompt, n.item.help or "Choose one of the options.")
        else:
            self.message(n.title or "", "This is a menu; press Enter to open it.")

    def save(self):
        self.saved = True
        self.dirty = False
        self.status = "Configuration will be written on exit."

    # ------------------------------------------------------------------ draw

    def draw(self, nodes):
        scr = self.scr
        scr.erase()
        h, w = scr.getmaxyx()
        title = " / ".join(
            (n.title if n.kind == "menu" else n.item.prompt) for n in self.path)
        scr.addnstr(0, 0, f" {self.cfg.title} ".ljust(w), w, curses.color_pair(1) | curses.A_BOLD)
        scr.addnstr(1, 1, title, w - 2, curses.A_BOLD)
        rows = h - 5
        sel, top = self.sel[-1], self.top[-1]
        if sel < top:
            top = sel
        if sel >= top + rows:
            top = sel - rows + 1
        self.top[-1] = top
        for i, n in enumerate(nodes[top: top + rows]):
            attr = curses.A_REVERSE if top + i == sel else curses.A_NORMAL
            scr.addnstr(3 + i, 2, self.label(n).ljust(w - 4), w - 4, attr)
        if top > 0:
            scr.addstr(2, w - 6, "(-)")
        if top + rows < len(nodes):
            scr.addstr(h - 2, w - 6, "(+)")
        keys = " Enter:select  Space:toggle  ?:help  Esc:back  s:save  q:quit "
        if self.status:
            keys = " " + self.status + " "
        scr.addnstr(h - 1, 0, keys.ljust(w - 1), w - 1, curses.color_pair(1))
        scr.refresh()

    def loop(self):
        while True:
            nodes = self.visible_nodes(self.path[-1])
            if nodes:
                self.sel[-1] = max(0, min(self.sel[-1], len(nodes) - 1))
            self.draw(nodes)
            c = self.scr.getch()
            self.status = ""
            cur = nodes[self.sel[-1]] if nodes else None
            rows = self.scr.getmaxyx()[0] - 5
            if c in (curses.KEY_UP, ord("k")):
                self.sel[-1] = max(0, self.sel[-1] - 1)
            elif c in (curses.KEY_DOWN, ord("j")):
                self.sel[-1] = min(len(nodes) - 1, self.sel[-1] + 1)
            elif c == curses.KEY_PPAGE:
                self.sel[-1] = max(0, self.sel[-1] - rows)
            elif c == curses.KEY_NPAGE:
                self.sel[-1] = min(len(nodes) - 1, self.sel[-1] + rows)
            elif c in (curses.KEY_ENTER, 10, 13, curses.KEY_RIGHT, ord("l")):
                if cur:
                    self.activate(cur)
            elif c == ord(" ") and cur and cur.kind == "config" and cur.item.type == "bool":
                self.activate(cur)
            elif c in (ord("y"), ord("n")) and cur and cur.kind == "config" \
                    and cur.item.type == "bool":
                self.set_bool(cur.item, chr(c))
            elif c in (ord("?"), ord("h")) and cur:
                self.help(cur)
            elif c in (curses.KEY_LEFT, 27, curses.KEY_BACKSPACE, 127):
                self.leave()
            elif c == ord("s"):
                self.save()
            elif c == ord("q"):
                if self.dirty and self.ask("Save the new configuration?"):
                    self.saved = True
                return self.saved


def run(cfg):
    """Run the interactive editor.  Returns True if the config should be saved."""

    def body(scr):
        curses.curs_set(0)
        curses.use_default_colors()
        curses.init_pair(1, curses.COLOR_WHITE, curses.COLOR_BLUE)
        curses.init_pair(2, curses.COLOR_BLACK, curses.COLOR_WHITE)
        curses.set_escdelay(25)
        scr.keypad(True)
        return MenuConfig(cfg, scr).loop()

    return curses.wrapper(body)
