#!/usr/bin/env python3
"""RPA-3.0 archive tool (Ren'Py). Usage:
  rpa.py list <archive.rpa>
  rpa.py extract <archive.rpa> <out_dir> [prefix_filter...]
"""
import os
import pickle
import sys
import zlib


class _SafeUnpickler(pickle.Unpickler):
    def find_class(self, module, name):  # index only contains builtins
        raise pickle.UnpicklingError(f"blocked class {module}.{name}")


def _b(x):
    return x.encode("latin1") if isinstance(x, str) else x


def read_index(path):
    with open(path, "rb") as f:
        header = f.readline().decode("ascii").split()
        if header[0] != "RPA-3.0":
            raise SystemExit(f"unsupported archive: {header[0]}")
        offset, key = int(header[1], 16), int(header[2], 16)
        f.seek(offset)
        data = zlib.decompress(f.read())
    raw = _SafeUnpickler(__import__("io").BytesIO(data), encoding="bytes").load()
    index = {}
    for name, parts in raw.items():
        name = _b(name).decode("utf-8")
        p = parts[0]
        off, ln = p[0] ^ key, p[1] ^ key
        prefix = _b(p[2]) if len(p) > 2 else b""
        index[name] = (off, ln, prefix)
    return index


def main():
    cmd, arc = sys.argv[1], sys.argv[2]
    index = read_index(arc)
    if cmd == "list":
        for name, (off, ln, _) in sorted(index.items()):
            print(f"{ln:>10} {name}")
        return
    out, filters = sys.argv[3], sys.argv[4:]
    with open(arc, "rb") as f:
        for name, (off, ln, prefix) in sorted(index.items()):
            if filters and not any(name.startswith(p) for p in filters):
                continue
            dst = os.path.normpath(os.path.join(out, name))
            if not dst.startswith(os.path.abspath(out)) and not dst.startswith(out):
                raise SystemExit(f"bad path in archive: {name}")
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            f.seek(off)
            with open(dst, "wb") as o:
                o.write(prefix + f.read(ln - len(prefix)))
    print("done")


if __name__ == "__main__":
    main()
