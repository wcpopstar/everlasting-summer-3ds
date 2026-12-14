#!/usr/bin/env python3
"""Safe loader for Ren'Py .rpyc (RPC2) files.

Never executes code from the file: every class referenced by the pickle is
replaced by a generic stub object that just records its fields.
"""
import io
import pickle
import struct
import zlib

_STUBS = {}


class Node:
    """Generic stand-in for any pickled Ren'Py class."""
    _module = "?"
    _name = "?"

    def __new__(cls, *args, **kw):
        # PyExpr & co are str subclasses pickled via NEWOBJ(cls, (text, ...))
        self = object.__new__(cls)
        self._args = args
        return self

    def __init__(self, *args, **kw):
        self.__dict__.update(kw)

    def __str__(self):
        if self._args and isinstance(self._args[0], str):
            return self._args[0]
        st = self.__dict__.get("_state")
        if isinstance(st, tuple) and len(st) > 1:
            return str(st[1])  # PyCode: (version, source, location, mode)
        return repr(self)

    def __setstate__(self, state):
        if isinstance(state, tuple) and len(state) == 2:
            d, slots = state
            if d:
                self.__dict__.update(d)
            if slots:
                self.__dict__.update(slots)
        elif isinstance(state, dict):
            self.__dict__.update(state)
        else:
            self._state = state

    # some renpy classes are list/dict subclasses
    def append(self, x):
        self.__dict__.setdefault("_items", []).append(x)

    def extend(self, xs):
        self.__dict__.setdefault("_items", []).extend(xs)

    def __setitem__(self, k, v):
        self.__dict__.setdefault("_map", {})[k] = v

    @property
    def cls(self):
        return f"{self._module}.{self._name}"

    def __repr__(self):
        return f"<{self.cls}>"


def _stub(module, name):
    key = (module, name)
    if key not in _STUBS:
        _STUBS[key] = type(name, (Node,), {"_module": module, "_name": name})
    return _STUBS[key]


_ALLOWED_BUILTINS = {
    ("__builtin__", "set"): set, ("builtins", "set"): set,
    ("__builtin__", "frozenset"): frozenset, ("builtins", "frozenset"): frozenset,
    ("__builtin__", "object"): object,
}


class SafeUnpickler(pickle.Unpickler):
    def find_class(self, module, name):
        if (module, name) in _ALLOWED_BUILTINS:
            return _ALLOWED_BUILTINS[(module, name)]
        if module == "copy_reg" and name == "_reconstructor":
            return lambda cls, base, state: cls()
        return _stub(module, name)


def read_slot(data, want=1):
    if not data.startswith(b"RENPY RPC2"):
        return zlib.decompress(data)  # legacy format
    pos = 10
    while True:
        slot, start, length = struct.unpack("<III", data[pos:pos + 12])
        if slot == 0:
            raise ValueError("slot not found")
        if slot == want:
            return zlib.decompress(data[start:start + length])
        pos += 12


def load(path):
    with open(path, "rb") as f:
        raw = read_slot(f.read())
    obj = SafeUnpickler(io.BytesIO(raw), encoding="utf-8", errors="surrogateescape").load()
    # (data_dict, stmts)
    return obj[1] if isinstance(obj, tuple) else obj


def walk(stmts):
    """Yield every AST node recursively (blocks, menus, ifs...)."""
    for s in stmts or []:
        yield s
        d = getattr(s, "__dict__", {})
        if "block" in d and isinstance(d["block"], list):
            yield from walk(d["block"])
        for e in d.get("entries", []) or []:
            if isinstance(e, tuple):
                for part in e:
                    if isinstance(part, list):
                        yield from walk(part)
        for e in d.get("items", []) or []:
            if isinstance(e, tuple) and len(e) >= 3 and isinstance(e[2], list):
                yield from walk(e[2])


def atl_lines(node, ind=0):
    """Render a Ren'Py ATL AST (RawBlock...) as readable pseudo-ATL lines."""
    p = "    " * ind
    n = type(node).__name__
    out = []
    if n == "RawBlock":
        if getattr(node, "animation", False):
            out.append(p + "animation")
        for st in node.statements:
            out += atl_lines(st, ind)
    elif n == "RawMultipurpose":
        parts = []
        if node.warper:
            parts.append(f"{node.warper} {node.duration}")
        elif str(node.duration) not in ("0", "None"):
            parts.append(f"pause {node.duration}")
        for e in node.expressions:
            expr, with_ = (e if isinstance(e, tuple) else (e, None))
            parts.append(str(expr) + (f" with {with_}" if with_ else ""))
        for k, v in node.properties:
            parts.append(f"{k} {v}")
        out.append(p + " ".join(parts))
    elif n == "RawRepeat":
        out.append(p + f"repeat {node.repeats if node.repeats else ''}".rstrip())
    elif n == "RawParallel":
        for b in node.blocks:
            out.append(p + "parallel:")
            out += atl_lines(b, ind + 1)
    elif n == "RawChoice":
        for chance, b in node.choices:
            out.append(p + f"choice {chance}:")
            out += atl_lines(b, ind + 1)
    elif n == "RawOn":
        for name, b in node.handlers.items():
            out.append(p + f"on {name}:")
            out += atl_lines(b, ind + 1)
    elif n == "RawTime":
        out.append(p + f"time {node.time}")
    elif n == "RawFunction":
        out.append(p + f"function {node.expr}")
    elif n == "RawEvent":
        out.append(p + f"event {node.name}")
    elif n == "RawContainsExpr":
        out.append(p + f"contains {node.expression}")
    elif n == "RawChild":
        for b in node.children:
            out.append(p + "contains:")
            out += atl_lines(b, ind + 1)
    else:
        out.append(p + f"<{n}>")
    return out
