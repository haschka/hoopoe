#!/usr/bin/env python3
"""Generate the key binding and command tables of hoopoe(1) from the
sources, so the manual cannot drift from the code.

usage: doc/gen-man-tables.py      (writes doc/hoopoe.1 from doc/hoopoe.1.in)
"""
import os, re, sys
src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")
ui = open(os.path.join(src, "ui.c")).read()
cmds = {}
for f in ("ui.c", "ui_mail.c", "ui_cal.c"):
    for name, doc in re.findall(r'\{"([a-z-]+)",\s*cmd_\w+,\s*VM_\w+,\s*\n?\s*"([^"]*)"\}', open(os.path.join(src, f)).read()):
        cmds[name] = doc
tab = re.search(r"default_bindings\[\] = \{(.*?)\n\};", ui, re.S).group(1)
binds = re.findall(r'\{(VM_\w+), "((?:[^"\\]|\\.)*)", "([a-z-]+)"\}', tab)

def esc(s):
    return s.replace("\\", "\\e").replace("-", "\\-")

def section(title, view):
    order, seen = [], {}
    for v, key, cmd in binds:
        if v != view: continue
        if cmd not in seen:
            seen[cmd] = []; order.append(cmd)
        seen[cmd].append(key.replace('\\"', '"'))
    out = ['.SS "%s"' % title]
    for cmd in order:
        out.append(".TP\n.B %s" % esc(",  ".join(seen[cmd])))
        out.append("%s \\fR(\\fI%s\\fR)" % (esc(cmds.get(cmd, "")), esc(cmd)))
    return "\n".join(out)

out = [section("Global", "VM_ALL"), section("Mail view", "VM_MAIL"),
       section("Calendar view", "VM_CAL"), '.SS "Command index"',
       "All commands can be run with \\fBM\\-x\\fR and bound in the \\fB[keys]\\fR section of",
       ".BR hoopoerc (5)."]
for name in sorted(cmds):
    out.append(".TP\n.B %s\n%s" % (esc(name), esc(cmds[name])))
doc = os.path.dirname(os.path.abspath(__file__))
tpl = open(os.path.join(doc, "hoopoe.1.in")).read()
page = tpl.replace("@KEYS@", "\n".join(out))
page = page.replace(".\\\" hoopoe(1) - template; doc/gen-man-tables.py turns this into hoopoe.1",
                    ".\\\" generated from hoopoe.1.in by doc/gen-man-tables.py - edit those instead")
open(os.path.join(doc, "hoopoe.1"), "w").write(page)
print("wrote doc/hoopoe.1 (%d commands)" % len(cmds))
