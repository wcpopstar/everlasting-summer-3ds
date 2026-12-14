#!/usr/bin/env python3
"""Lightweight .rpyc -> readable .rpy printer (for debugging the port).
Usage: rpy_lite.py <file.rpyc> [out.rpy]
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpyc  # noqa: E402


def imspec_str(im):
    name, expr, tag, at_list, layer, zorder, behind = im[:7]
    s = " ".join(name) if name else f"expression {expr}"
    if at_list:
        s += " at " + ", ".join(str(a) for a in at_list)
    if tag:
        s += f" as {tag}"
    if zorder:
        s += f" zorder {zorder}"
    if behind:
        s += " behind " + ", ".join(behind)
    return s


def q(t):
    return '"' + t.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def emit(stmts, ind, out):
    p = "    " * ind
    for s in stmts or []:
        n = type(s).__name__
        if n == "Label":
            out.append(f"{p}label {s.name}:")
            emit(s.block, ind + 1, out)
        elif n == "Say":
            who = f"{s.who} " if s.who else ""
            w = f" with {s.with_}" if s.with_ else ""
            out.append(f"{p}{who}{q(s.what)}{w}")
        elif n in ("Scene", "Show"):
            kw = n.lower()
            out.append(f"{p}{kw} {imspec_str(s.imspec) if s.imspec else ''}" + (":  # ATL" if s.atl is not None else ""))
        elif n == "Hide":
            out.append(f"{p}hide {imspec_str(s.imspec)}")
        elif n == "With":
            if str(s.expr) != "None":
                out.append(f"{p}with {s.expr}")
        elif n == "UserStatement":
            out.append(f"{p}{s.line}")
        elif n == "Python":
            code = str(s.code)
            if "\n" in code.strip():
                out.append(f"{p}python:")
                out.extend(f"{p}    {l}" for l in code.splitlines())
            else:
                out.append(f"{p}$ {code.strip()}")
        elif n == "If":
            for i, (cond, block) in enumerate(s.entries):
                kw = "if" if i == 0 else ("else" if str(cond) == "True" else "elif")
                out.append(f"{p}{kw}{'' if kw == 'else' else ' ' + str(cond)}:")
                emit(block, ind + 1, out)
        elif n == "Menu":
            out.append(f"{p}menu:")
            for label, cond, block in s.items:
                c = f" if {cond}" if str(cond) != "True" else ""
                out.append(f"{p}    {q(label)}{c}:" if block is not None else f"{p}    {q(label)}")
                if block is not None:
                    emit(block, ind + 2, out)
        elif n == "Jump":
            out.append(f"{p}jump {'expression ' if s.expression else ''}{s.target}")
        elif n == "Call":
            out.append(f"{p}call {s.label}")
        elif n == "Return":
            out.append(f"{p}return")
        elif n == "Pass":
            out.append(f"{p}pass")
        elif n in ("Translate", "EndTranslate", "TranslateString"):
            if n == "Translate" and s.language is None:
                emit(s.block, ind, out)
        elif n == "Init":
            out.append(f"{p}init {s.priority}:")
            emit(s.block, ind + 1, out)
        else:
            out.append(f"{p}# <{n}>")


def main():
    stmts = rpyc.load(sys.argv[1])
    out = []
    emit(stmts, 0, out)
    text = "\n".join(out) + "\n"
    if len(sys.argv) > 2:
        open(sys.argv[2], "w", encoding="utf-8").write(text)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
